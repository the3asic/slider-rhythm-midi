#pragma once

#include <juce_audio_processors/juce_audio_processors.h>
#include <array>
#include <atomic>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <utility>
#include <vector>
#include "MappingPresets.h"
#include "SequencerEngine.h"
#include "UiPreferences.h"
#include "UpstreamCompatibility.h"

class SliderRhythmMidiProcessor final : public juce::AudioProcessor {
public:
    static constexpr int kCurrentProjectVersion = 5;
    // Strictly below JUCE 9.0.2's MidiBuffer uint16 total-size wrap threshold (65530 bytes).
    static constexpr int kMaxSafeMidiMessageBytes = 16384;

    // Keep existing indices 0..13 stable for saved XML backwards compatibility; append new controls after macro.
    enum Control {
        slot = 0,
        rate = 1,
        velocity = 2,
        groove = 3,
        modAmount = 4,
        mute = 5,
        modMode = 6,
        note = 7,
        channel = 8,
        length = 9,
        grid = 10,
        solo = 11,
        globalSwing = 12,
        macro = 13,
        controlCount = 14
    };
    enum class BindingKind : uint8_t { cc = 0, note = 1 };
    enum class TriggerMode : uint8_t { toggle = 0, momentary = 1 };

    struct Binding {
        int cc = -1; // CC number (0..127) when kind==cc, or MIDI note number (0..127) when kind==note.
        int channel = 0;
        BindingKind kind = BindingKind::cc;
        TriggerMode triggerMode = TriggerMode::toggle;
        bool lastHigh = false;
    };
    using BindingArray = std::array<std::array<Binding, controlCount>, sliderseq::maxTracks>;

    struct UnknownXmlExtras {
        int sourceVersion = kCurrentProjectVersion;
        std::vector<std::pair<std::string, std::string>> rootAttrs;
        std::vector<std::string> extraChildren;
    };

    struct Snapshot {
        uint64_t snapshotVersion = 0;
        sliderseq::State sequence = sliderseq::makeDefaultState();
        BindingArray bindings {};
        sliderseq::PlaybackMode playbackMode = sliderseq::PlaybackMode::gen;
        bool playRecordedMidi = false; // Mirror of playbackMode == PlaybackMode::thru for compatibility.
        bool padControlEnabled = true;
        bool noteLearnEnabled = false;
        TriggerMode learnTriggerMode = TriggerMode::toggle;
        mappingpresets::Preset activeMappingPreset = mappingpresets::makeDefaultKitPreset();
        std::shared_ptr<const UnknownXmlExtras> preservedFutureXml {};
    };

    enum class UndoScope : uint8_t {
        patternSlot = 0,
        singleTrack = 1,
        allTracksAndMapping = 2,
        bindings = 3,
        trackMidiNote = 4
    };

    enum class OpKind : uint8_t {
        setTrackCount,
        setPlaybackMode,
        setUnmappedMode,
        setInputChannelMatch,
        setGlobalSwing,
        setSwingGrid,
        setSlot,
        setActiveZones,
        setTopMode,
        setMidMode,
        setBottomMode,
        setMacroValue,
        setRate,
        setVelocity,
        setGroove,
        setModShape,
        setModAmount,
        setLoopStepsOverride,
        setGateTicks,
        setChokeMask,
        setMuted,
        setSolo,
        setExclusiveSolo,
        setMidiNote,
        setMidiChannel,
        setStep,
        setPatternLength,
        setPatternVelocityScale,
        resizePattern,
        setPattern,
        setBinding
    };

    struct StateOp {
        uint64_t seq = 0;
        uint64_t baseUiSeq = 0; // Audio-thread audioState.seq when audio pushed this op.
        OpKind kind = OpKind::setSlot;
        int track = 0;
        int slotIndex = 0; // Pattern index 0..11 for pattern ops, or Control index for setBinding.
        int arg0 = 0;
        int arg1 = 0;
        int arg2 = 0;
        int arg3 = 0;
        double darg = 0.0;
        bool barg = false;
        bool syncHostBaseline = false; // True only when message thread also synced APVTS for this op.
        float hostBaselineValue = 0.0f;
        bool hasAudioObservedHostVal = false;
        float audioObservedHostVal = 0.0f;
        uint32_t audioHostEpoch = 0;
        uint64_t slotBaselineGen = 0;
        sliderseq::RenderPattern pattern {};
    };

    static void compactVst3OutputBuffer (const juce::MidiBuffer& src, juce::MidiBuffer& dst,
                                         int numSamples, size_t maxEvents = 2048) noexcept;

    static bool supportsNoteLearnControl (Control control) noexcept {
        return control == mute || control == solo || control == slot || control == rate || control == modMode;
    }

    static const char* controlXmlKey (Control c) noexcept;
    static const char* controlDisplayName (Control c) noexcept;
    static int controlFromXmlKey (const juce::String& key) noexcept;

    SliderRhythmMidiProcessor();
    ~SliderRhythmMidiProcessor() override;

    void prepareToPlay (double sampleRate, int samplesPerBlock) override;
    void releaseResources() override;
    void processBlock (juce::AudioBuffer<float>&, juce::MidiBuffer&) override;
    void processBlock (juce::AudioBuffer<double>&, juce::MidiBuffer&) override;
    void processBlockBypassed (juce::AudioBuffer<float>&, juce::MidiBuffer&) override;
    void processBlockBypassed (juce::AudioBuffer<double>&, juce::MidiBuffer&) override;
    bool supportsDoublePrecisionProcessing() const override { return true; }
    bool isBusesLayoutSupported (const BusesLayout&) const override;

    juce::AudioProcessorEditor* createEditor() override;
    bool hasEditor() const override { return true; }
    const juce::String getName() const override { return JucePlugin_Name; }
    bool acceptsMidi() const override { return true; }
    bool producesMidi() const override { return true; }
    bool isMidiEffect() const override { return true; }
    double getTailLengthSeconds() const override { return 0.0; }
    int getNumPrograms() override { return 1; }
    int getCurrentProgram() override { return 0; }
    void setCurrentProgram (int) override {}
    const juce::String getProgramName (int index) override { return index == 0 ? juce::String ("Default") : juce::String {}; }
    void changeProgramName (int, const juce::String&) override {}
    void getStateInformation (juce::MemoryBlock&) override;
    void setStateInformation (const void*, int) override;

    std::shared_ptr<const Snapshot> snapshot();
    void edit (const std::function<void (Snapshot&)>&);
    void editUndoable (const std::string& description, UndoScope scope, int trackIdx, int slotIdx,
                       const std::function<void (Snapshot&)>& change);
    void recordUndoTransition (const std::string& description, UndoScope scope, int trackIdx, int slotIdx,
                               const Snapshot& before, const Snapshot& after);
    bool undo();
    bool redo();
    bool canUndo() const;
    bool canRedo() const;
    std::string undoDescription() const;
    std::string redoDescription() const;

    void applyUiOp (StateOp op);
    void armMidiLearn (int track, Control control);
    void cancelMidiLearn() { learnTarget.store (-1, std::memory_order_release); }
    int getLearnTarget() const { return learnTarget.load (std::memory_order_acquire); }
    void setPadControlEnabled (bool enabled) noexcept;
    bool isPadControlEnabled() const noexcept { return padControlEnabled.load (std::memory_order_acquire); }
    void setNoteLearnEnabled (bool enabled) noexcept;
    bool isNoteLearnEnabled() const noexcept { return noteLearnEnabled.load (std::memory_order_acquire); }
    void setLearnTriggerMode (TriggerMode mode) noexcept;
    TriggerMode getLearnTriggerMode() const noexcept { return static_cast<TriggerMode> (learnTriggerMode.load (std::memory_order_acquire)); }
    void clearBinding (int trackIndex, Control control);
    void clearAllBindings();

    // RT-safe live audition & MIDI-input note capture for the visual Note Picker popover.
    struct NotePickerCapturePoll {
        int capturedNote = -1;
        bool stillArmed = false;
    };

    void triggerAuditionNote (int channel, int note, int velocity) noexcept {
        if (! isAuditionAvailable()) return;
        const uint32_t ch = static_cast<uint32_t> (std::clamp (channel, 1, 16));
        const uint32_t n = static_cast<uint32_t> (std::clamp (note, 0, 127));
        const uint32_t v = static_cast<uint32_t> (std::clamp (velocity, 1, 127));
        const uint32_t packed = (1u << 24) | (ch << 16) | (n << 8) | v;
        const auto scope = auditionFifo.write (1);
        if (scope.blockSize1 > 0) {
            auditionQueue[static_cast<size_t> (scope.startIndex1)] = packed;
        } else {
            // Bounded burst overflow: keep latest requested preview hit in overflow slot without heap allocation.
            pendingAuditionOverflow.store (packed, std::memory_order_release);
        }
    }
    uint32_t armNotePickerCapture() noexcept {
        // Enforce strict mutual exclusion with MIDI Learn.
        learnTarget.store (-1, std::memory_order_release);
        const uint32_t gen = notePickerGenCounter.fetch_add (1u, std::memory_order_acq_rel) + 1u;
        const uint64_t armedState = (static_cast<uint64_t> (gen) << 32) | kCaptureArmedBit | kCaptureNoNote;
        notePickerCaptureState.store (armedState, std::memory_order_release);
        return gen;
    }
    void cancelNotePickerCapture (uint32_t expectedGen = 0u) noexcept {
        uint64_t cur = notePickerCaptureState.load (std::memory_order_acquire);
        for (;;) {
            const uint32_t curGen = static_cast<uint32_t> (cur >> 32);
            if (expectedGen != 0u && curGen != expectedGen) return;
            const uint64_t disarmed = (static_cast<uint64_t> (curGen) << 32) | kCaptureNoNote;
            if (notePickerCaptureState.compare_exchange_weak (cur, disarmed, std::memory_order_acq_rel))
                return;
        }
    }
    bool isNotePickerCaptureArmed (uint32_t expectedGen = 0u) const noexcept {
        const uint64_t cur = notePickerCaptureState.load (std::memory_order_acquire);
        if ((cur & kCaptureArmedBit) == 0u) return false;
        if (expectedGen != 0u && static_cast<uint32_t> (cur >> 32) != expectedGen) return false;
        return true;
    }
    NotePickerCapturePoll pollNotePickerCapture (uint32_t expectedGen = 0u) noexcept {
        uint64_t cur = notePickerCaptureState.load (std::memory_order_acquire);
        for (;;) {
            const uint32_t curGen = static_cast<uint32_t> (cur >> 32);
            if (expectedGen != 0u && curGen != expectedGen)
                return { -1, false };
            const uint32_t noteVal = static_cast<uint32_t> (cur & 0xFFu);
            if (noteVal <= 127u) {
                const uint64_t cleared = (static_cast<uint64_t> (curGen) << 32) | kCaptureNoNote;
                if (notePickerCaptureState.compare_exchange_weak (cur, cleared, std::memory_order_acq_rel))
                    return { static_cast<int> (noteVal), false };
                continue;
            }
            return { -1, (cur & kCaptureArmedBit) != 0u };
        }
    }
    int pollNotePickerCapturedNote() noexcept {
        return pollNotePickerCapture (0u).capturedNote;
    }
    bool isAuditionAvailable() const noexcept {
        return ! audioBypassed.load (std::memory_order_acquire)
            && ! allThruActive.load (std::memory_order_acquire);
    }

    bool isHostPlaying() const { return hostPlaying.load (std::memory_order_relaxed); }
    bool hasHostPosition() const { return hostPositionAvailable.load (std::memory_order_relaxed); }
    bool isHostRecording() const { return hostRecording.load (std::memory_order_relaxed); }
    double getLastKnownBpm() const noexcept { return lastKnownBpm.load (std::memory_order_relaxed); }
    int getLastTimeSigNumerator() const noexcept { return lastTimeSigNum.load (std::memory_order_relaxed); }
    int getLastTimeSigDenominator() const noexcept { return lastTimeSigDen.load (std::memory_order_relaxed); }
    bool hasValidLoopRange() const noexcept { return lastHasValidLoop.load (std::memory_order_relaxed); }
    double getLastLoopStartTick() const noexcept { return lastLoopStartTick.load (std::memory_order_relaxed); }
    unsigned long long generatedNoteCount() const { return generatedNotes.load (std::memory_order_relaxed); }
    uint64_t stateVersion() const noexcept { return version.load (std::memory_order_acquire); }
    bool hasPendingHostOrAudioChanges() const noexcept;
    void syncAudioCcToApvts();
    int getActiveStep (int trackIndex) const noexcept {
        if (trackIndex < 0 || trackIndex >= sliderseq::maxTracks) return -1;
        return activeSteps[static_cast<size_t> (trackIndex)].load (std::memory_order_relaxed);
    }

    juce::AudioProcessorValueTreeState& parameters() noexcept { return apvts; }
    static juce::String paramId (int trackIndex, const char* suffix);
    static juce::String globalSwingParamId() { return "global_swing"; }
    void setHostParamValue (int trackIndex, const char* suffix, float plainValue, bool wrapGesture = true);
    void setGlobalSwingValue (int plainValue, bool wrapGesture = true);
    void setSwingGrid (sliderseq::SwingGrid grid);
    void setTrackActiveZones (int trackIndex, int zones);
    void setTrackTopMode (int trackIndex, sliderseq::EndZoneMode mode);
    void setTrackMidMode (int trackIndex, sliderseq::MidRouteMode mode);
    void setTrackBottomMode (int trackIndex, sliderseq::EndZoneMode mode);
    void setTrackMacroZones (int trackIndex, const std::array<sliderseq::MacroZone, sliderseq::maxMacroZones>& zones,
                             int zoneCount, const std::string& undoDesc = "Edit Macro Zones");
    void applyTrackMacroPreset (int trackIndex, sliderseq::MacroZonePreset preset, const std::string& undoDesc);
    void setInputChannelMatch (sliderseq::InputChannelMatch matchMode);
    void loadMappingPreset (const mappingpresets::Preset& preset);
    void setActiveMappingPresetBaseline (const mappingpresets::Preset& preset);
    void unmuteAllTracks();
    void unsoloAllTracks();
    void soloTrackExclusive (int trackIndex);
    void toggleTrackSoloAdditive (int trackIndex);
    void reorderTrack (int fromIndex, int toIndex);
    void removeTrackAt (int trackIndex);
    void duplicateTrackToNew (int sourceIndex);
    void duplicateTrackInto (int sourceIndex, int destIndex);

private:
    static constexpr int kTrackHostParamCount = 9;
    static constexpr size_t kVst3SafeEventBudget = 2048;
    static constexpr size_t kSpareMidiPoolSize = 64;
    static constexpr size_t kSpareMidiBufferBytes = 32768;
    static constexpr size_t kKnownLargePtrCount = 64;
    static constexpr size_t kPendingReleaseCapacity = 64; // Non-note/non-pedal critical releases (e.g. CC120/123 panic)
    static constexpr size_t kMaxUndoHistory = 64;
    static constexpr uint64_t kCaptureArmedBit = 1ull << 8;
    static constexpr uint64_t kCaptureNoNote = 0xFFull;
    static constexpr uint32_t kDirtyBit = 0x80000000u;

    struct HostSlotRecord {
        bool valid = false;
        bool hasRawValue = true;
        uint64_t recordSeq = 0;
        uint64_t baselineGen = 0;
        uint64_t audioSlotSeq = 0;
        uint64_t audioOpSeq = 0;
        int resolvedSlot = sliderseq::defaultTrackSlot;
        float rawValue = 0.0f;
    };

    struct WaitFreeHostSlotCell {
        std::array<HostSlotRecord, 3> slots {};
        int writerIdx = 1;
        mutable int readerIdx = 2;
        mutable std::atomic<uint32_t> sharedIdx { 0u };

        void publish (const HostSlotRecord& rec) noexcept {
            slots[static_cast<size_t> (writerIdx)] = rec;
            const uint32_t prev = sharedIdx.exchange (static_cast<uint32_t> (writerIdx) | kDirtyBit,
                                                      std::memory_order_acq_rel);
            writerIdx = static_cast<int> (prev & 3u);
        }

        void clear() noexcept {
            publish (HostSlotRecord {});
        }

        const HostSlotRecord& peekLatest() const noexcept {
            if ((sharedIdx.load (std::memory_order_acquire) & kDirtyBit) != 0u) {
                const uint32_t prev = sharedIdx.exchange (static_cast<uint32_t> (readerIdx),
                                                          std::memory_order_acq_rel);
                readerIdx = static_cast<int> (prev & 3u);
            }
            return slots[static_cast<size_t> (readerIdx)];
        }
    };

    struct TrackParamPtrs {
        std::atomic<float>* slot = nullptr;
        std::atomic<float>* mute = nullptr;
        std::atomic<float>* solo = nullptr;
        std::atomic<float>* velocity = nullptr;
        std::atomic<float>* rate = nullptr;
        std::atomic<float>* groove = nullptr;
        std::atomic<float>* modAmount = nullptr;
        std::atomic<float>* loopSteps = nullptr;
        std::atomic<float>* macro = nullptr;
    };

    struct FullAudioState {
        uint64_t seq = 0;
        uint64_t audioOpSeq = 0;
        uint32_t restoreGen = 1;
        bool bindingsTouchedByUi = false;
        sliderseq::RenderState render {};
        BindingArray bindings {};
        float hostBaselineGlobalSwing = 0.0f;
        std::array<std::array<float, kTrackHostParamCount>, sliderseq::maxTracks> hostBaselineParams {};
        std::array<uint64_t, sliderseq::maxTracks> slotBaselineGen {};
        std::array<uint64_t, sliderseq::maxTracks> syncedAudioHostSlotSeq {};
    };

    // Compact routing snapshot (~320 bytes instead of 7,576-byte RenderState) for cheap audio-thread diff checks.
    struct RoutingTrackInfo {
        bool audible = false;
        int midiNote = 36;
        int midiChannel = 10;
        int slot = sliderseq::defaultTrackSlot;
        int activeZones = 12;
        sliderseq::EndZoneMode topMode = sliderseq::EndZoneMode::thru;
        sliderseq::MidRouteMode midMode = sliderseq::MidRouteMode::gen;
        sliderseq::EndZoneMode bottomMode = sliderseq::EndZoneMode::block;
        bool muted = false;
        bool solo = false;
    };

    struct RoutingSnapshot {
        int trackCount = 4;
        sliderseq::PlaybackMode playbackMode = sliderseq::PlaybackMode::gen;
        sliderseq::UnmappedRouteMode unmappedMode = sliderseq::UnmappedRouteMode::thru;
        sliderseq::InputChannelMatch inputChannelMatch = sliderseq::InputChannelMatch::autoLiveCh1;
        bool legacyThruBypassesMuteSolo = false;
        std::array<RoutingTrackInfo, sliderseq::maxTracks> tracks {};
    };

    // Field- and pattern-slot-granular overlay published when audioToUiFifo overflows:
    // tracks every track field AND every (track, slot) pattern grid/length pair independently with per-field opSeq
    // so multi-slot edits, LEN-before-GRID resizes, and binding moves survive FIFO overflow losslessly.
    struct AudioRecoveryOverlay {
        uint64_t baseUiSeq = 0;
        uint64_t audioOpSeq = 0;
        uint32_t restoreGen = 1;
        bool globalSwingDirty = false;
        int globalSwing = 0;
        float globalSwingObservedHostVal = 0.0f;
        uint32_t globalSwingHostEpoch = 0;
        uint64_t globalSwingOpSeq = 0;

        enum FieldBit : uint32_t {
            bitSlot        = 1u << 0,
            bitMuted       = 1u << 1,
            bitSolo        = 1u << 2,
            bitVelocity    = 1u << 3,
            bitRate        = 1u << 4,
            bitGroove      = 1u << 5,
            bitModAmount   = 1u << 6,
            bitLoopSteps   = 1u << 7,
            bitMacroValue  = 1u << 8,
            bitModShape    = 1u << 9,
            bitMidiNote    = 1u << 10,
            bitMidiChannel = 1u << 11
        };

        struct TrackOverlay {
            uint32_t dirtyMask = 0;
            int slot = sliderseq::defaultTrackSlot;
            int lastPatternSlot = sliderseq::defaultTrackSlot;
            bool muted = false;
            bool solo = false;
            int velocity = 100;
            double rate = 1.0;
            int groove = 100;
            int modAmount = 50;
            int loopStepsOverride = 0;
            int macroValue = 0;
            sliderseq::ModShape modShape = sliderseq::ModShape::rampUp;
            int midiNote = 36;
            int midiChannel = 10;
            std::array<float, kTrackHostParamCount> hostObservedVals {};
            std::array<uint32_t, kTrackHostParamCount> hostEpochs {};
            std::array<uint64_t, kTrackHostParamCount> hostOpSeqs {};
            uint16_t patternDirtyMask = 0;
            std::array<int, sliderseq::slotsPerTrack> patternGrid {};
            std::array<int, sliderseq::slotsPerTrack> patternLength {};
            std::array<uint64_t, sliderseq::slotsPerTrack> patternOpSeq {};
            std::array<bool, controlCount> bindingDirty {};
            std::array<Binding, controlCount> bindings {};
            std::array<uint64_t, controlCount> bindingOpSeq {};
        };

        std::array<TrackOverlay, sliderseq::maxTracks> tracks {};
    };

    struct ActiveNote {
        int trackIndex = 0;
        int channel = 10;
        int note = 36;
        double remainingSamples = 0.0;
        bool active = false;
    };

    enum class VoiceOwner : uint8_t {
        none = 0,
        generated = 1,
        thru = 2,
        audition = 3
    };

    struct CommittedOnsetKey {
        uint32_t transportGen = 0;
        int64_t nominalTickQ16 = 0;
        int subIndex = -1;
    };

    struct PendingRelease {
        uint8_t bytes[3] {};
    };

    struct ApvtsSyncDelta {
        bool syncGlobalSwing = false;
        float globalSwing = 0.0f;
        bool globalFromAudioCc = false;
        uint64_t globalAudioOpSeq = 0;
        float globalObservedHostVal = 0.0f;
        uint32_t globalHostEpoch = 0;
        std::array<std::array<bool, kTrackHostParamCount>, sliderseq::maxTracks> dirty {};
        std::array<std::array<float, kTrackHostParamCount>, sliderseq::maxTracks> values {};
        std::array<std::array<bool, kTrackHostParamCount>, sliderseq::maxTracks> fromAudioCc {};
        std::array<std::array<uint64_t, kTrackHostParamCount>, sliderseq::maxTracks> audioOpSeq {};
        std::array<std::array<float, kTrackHostParamCount>, sliderseq::maxTracks> observedHostVal {};
        std::array<std::array<uint32_t, kTrackHostParamCount>, sliderseq::maxTracks> hostEpoch {};
    };

    struct UndoEntry {
        std::string description;
        UndoScope scope = UndoScope::patternSlot;
        int trackIdx = 0;
        int slotIdx = 0;
        Snapshot before {};
        Snapshot after {};
    };

    struct NonRtSyncTimer final : public juce::Timer {
        explicit NonRtSyncTimer (SliderRhythmMidiProcessor& ownerIn) noexcept : owner (ownerIn) {}
        void timerCallback() override;
        SliderRhythmMidiProcessor& owner;
    };

    static BusesProperties makeBusesProperties();
    juce::AudioProcessorValueTreeState::ParameterLayout createParameterLayout();
    static uint32_t packSlotFormat (int activeZones, sliderseq::EndZoneMode topMode, sliderseq::EndZoneMode bottomMode) noexcept;
    static RoutingSnapshot captureRoutingSnapshot (const sliderseq::RenderState& render) noexcept;
    void applyOpToAudio (const StateOp& op, FullAudioState& target) noexcept;
    static void applyOpToSnapshot (const StateOp& op, Snapshot& target);
    static FullAudioState makeAudioState (const Snapshot& src, uint64_t seq, uint64_t drainedAudioOpSeq,
                                          uint32_t restoreGenVal, bool bindingsTouched,
                                          float baselineGlobalSwing,
                                          const std::array<std::array<float, kTrackHostParamCount>, sliderseq::maxTracks>& baselineParams,
                                          const std::array<uint64_t, sliderseq::maxTracks>& slotBaselineGens,
                                          const std::array<uint64_t, sliderseq::maxTracks>& syncedAudioSlotSeqs) noexcept;
    static bool shouldPassNoteThrough (const sliderseq::RenderState& render, int channel, int note) noexcept;
    static bool isProtectedControlCc (int ccNumber) noexcept;
    static int midiMessagePriorityTier (const uint8_t* data, int numBytes) noexcept;

    float loadRawTrackParam (int trackIndex, int paramIdx) const noexcept;
    void bumpMessageSlotBaselineLocked (size_t trackIdx) noexcept;
    bool sampleAndResolveMessageHostSlotLocked (size_t trackIdx, float& outSampledRaw,
                                                uint64_t& outObservedAudioSeq, int& outResolvedSlot,
                                                bool& outHasNewerAudio, bool& outMatchesAudioRaw,
                                                bool& outConsistent) const noexcept;
    bool isAudioHostParamStillCurrentLocked (int trackIndex, int paramIdx, float observedVal, uint32_t observedEpoch,
                                             float* outCurrentRaw = nullptr) const noexcept;
    void recomputePendingAudioCcFlagLocked() noexcept;
    void updateSlotFormatConfigsLocked() noexcept;
    void drainAudioToUiLocked();
    ApvtsSyncDelta captureDirtyApvtsDeltaLocked (const Snapshot& before, const Snapshot& after);
    ApvtsSyncDelta captureFullApvtsDeltaLocked (const Snapshot& state);
    void mergePendingAudioCcIntoDeltaLocked (ApvtsSyncDelta& delta);
    void markInFlightApvtsPendingLocked (const ApvtsSyncDelta& delta);
    void applyApvtsSyncDelta (const ApvtsSyncDelta& delta);
    bool syncApvtsToSnapshotLocked();
    void syncSingleTrackSlotApvts (int trackIndex);
    void notifyHostNonParameterChange();
    void refillRecycledSpareMidiBuffers();
    void applyUndoScope (const Snapshot& source, UndoScope scope, int trackIdx, int slotIdx, Snapshot& dest);
    void pullHostParamsIntoAudio (juce::MidiBuffer& outMidi) noexcept;
    void publishFullStateLocked (bool bindingsTouched = false, bool markBulkRequired = false);
    void recordOpInAudioOverlay (const StateOp& op, const BindingArray* prevBindings = nullptr) noexcept;
    void clearSupersededOverlayField (const StateOp& op) noexcept;
    void pushAudioToUiOp (StateOp op, const BindingArray* prevBindings = nullptr) noexcept;
    void publishAudioRecoverySlot() noexcept;
    void rebuildControlLookupMasks() noexcept;
    bool isPotentialControlMessage (const uint8_t* data, int numBytes) const noexcept;
    void syncFromUi (juce::MidiBuffer& outMidi) noexcept;
    bool hasPendingReleaseForNote (int channel, int note) const noexcept;
    void enqueuePendingRelease (uint8_t b0, uint8_t b1, uint8_t b2) noexcept;
    void drainPendingCriticalReleases (juce::MidiBuffer& outMidi, size_t& criticalAndNoteCount) noexcept;
    void handleZeroSampleBlock (const juce::MidiBuffer& midi, bool bypassed) noexcept;
    bool canEmitNoteOnInBlock (size_t criticalAndNoteCount) const noexcept;
    bool wasOnsetCommitted (const sliderseq::OnsetEvent& ev) const noexcept;
    void recordCommittedOnset (const sliderseq::OnsetEvent& ev) noexcept;
    void flushTrackNotes (int trackIndex, int samplePos, juce::MidiBuffer& outMidi) noexcept;
    void flushAllActiveNotes (int samplePos, juce::MidiBuffer& outMidi) noexcept;
    void flushAllPassedThruNotes (int samplePos, juce::MidiBuffer& outMidi, bool trackSuppressedReleases = true) noexcept;
    void flushPedals (int samplePos, juce::MidiBuffer& outMidi) noexcept;
    void flushRemovedOrChangedTracks (const RoutingSnapshot& before, const sliderseq::RenderState& after,
                                      int samplePos, juce::MidiBuffer& outMidi) noexcept;
    void routeIncomingMidi (const uint8_t* data, int numBytes, int samplePos, juce::MidiBuffer& outMidi,
                            size_t& criticalAndNoteCount, size_t& tier3Count) noexcept;
    void routeAllThruVerbatim (const uint8_t* data, int numBytes, int samplePos, juce::MidiBuffer& outMidi,
                               size_t& criticalAndNoteCount, size_t& tier3Count) noexcept;
    void advanceActiveNotes (int segStart, int dtSamples, bool inclusiveEnd, juce::MidiBuffer& outMidi, size_t& criticalAndNoteCount) noexcept;
    void drainPassthroughUntil (int limitSampleExclusive, int spanStartSample, int& cursor,
                                juce::MidiBufferIterator& midiIt, const juce::MidiBufferIterator& midiEnd, int numSamples,
                                juce::MidiBuffer& outMidi, size_t& criticalAndNoteCount, size_t& tier3Count) noexcept;
    void renderMusicalPiece (double pieceStartTick, double pieceEndTick, double pieceElapsedTicks,
                             const sliderseq::RenderWindowContext& windowCtx,
                             int spanStartSample, int spanSamples, int& cursor, double ticksPerSample,
                             juce::MidiBufferIterator& midiIt, const juce::MidiBufferIterator& midiEnd, int numSamples,
                             juce::MidiBuffer& outMidi, size_t& criticalAndNoteCount, size_t& tier3Count, int splitDepth = 0) noexcept;
    bool applyIncomingControl (const uint8_t* data, int numBytes, int samplePos, juce::MidiBuffer& outMidi, bool allowStateMutation) noexcept;
    void updateToggleEdgeOnly (int ch, int cc, int val) noexcept;
    void updateActiveSteps (double tick, bool playing) noexcept;
    void beginAuditionBlock (int numSamples, juce::MidiBuffer& outMidi, size_t& criticalAndNoteCount) noexcept;
    void finishAuditionBlock (int numSamples, juce::MidiBuffer& outMidi, size_t& criticalAndNoteCount) noexcept;
    void flushAuditionVoice (int samplePos, juce::MidiBuffer& outMidi, size_t* criticalAndNoteCount = nullptr) noexcept;
    void preemptAuditionVoiceIfMatches (int ch, int note, int samplePos, juce::MidiBuffer& outMidi, size_t& criticalAndNoteCount) noexcept;
    void discardPendingAuditionAndCapture() noexcept;
    void compactVst3ForCommit (const juce::MidiBuffer& src, juce::MidiBuffer& dst, int numSamples, size_t maxEvents) noexcept;
    void commitMidiOutput (juce::MidiBuffer& dest, int numSamples) noexcept;

    template<typename Sample> void renderBlock (juce::AudioBuffer<Sample>&, juce::MidiBuffer&);
    template<typename Sample> void renderBypassed (juce::AudioBuffer<Sample>&, juce::MidiBuffer&);

    // Cached host identity flags (computed once on message thread in constructor, read-only on audio thread).
    bool isLogicAuHost = false;

    // Declared BEFORE apvts so per-track slot parameter format lambdas outlive apvts safely.
    std::array<std::atomic<uint32_t>, sliderseq::maxTracks> slotFormatConfig {};

    // Message-thread authoritative state (never touched by audio thread).
    juce::AudioProcessorValueTreeState apvts;
    std::atomic<float>* globalSwingParam = nullptr;
    float lastHostGlobalSwing = 0.0f;
    float lastSnapshotGlobalSwing = 0.0f;
    float lastPluginWritebackGlobalRaw = 0.0f;
    bool hasPluginWritebackGlobalRaw = false;
    std::array<TrackParamPtrs, sliderseq::maxTracks> paramPtrs {};
    std::array<std::array<float, kTrackHostParamCount>, sliderseq::maxTracks> lastHostParamValues {};
    std::array<std::array<float, kTrackHostParamCount>, sliderseq::maxTracks> lastSnapshotHostValues {};
    std::array<std::array<float, kTrackHostParamCount>, sliderseq::maxTracks> lastPluginWritebackRaw {};
    std::array<std::array<bool, kTrackHostParamCount>, sliderseq::maxTracks> hasPluginWritebackRaw {};
    std::atomic<uint32_t> audioGlobalSwingHostEpoch { 0 };
    std::array<std::array<std::atomic<uint32_t>, kTrackHostParamCount>, sliderseq::maxTracks> audioTrackHostEpoch {};
    std::atomic<uint64_t> globalSwingWriteback { 0 };
    std::array<std::array<std::atomic<uint64_t>, kTrackHostParamCount>, sliderseq::maxTracks> trackParamWriteback {};
    std::array<std::atomic<uint64_t>, sliderseq::maxTracks> audioHostSlotSeq {};
    std::array<WaitFreeHostSlotCell, sliderseq::maxTracks> audioHostSlotCells {};
    std::array<WaitFreeHostSlotCell, sliderseq::maxTracks> messageHostSlotCells {};

    // Strict lock ordering: apvtsNotifyMutex (outer, recursive) -> messageMutex (inner). Audio thread locks neither.
    mutable std::recursive_mutex apvtsNotifyMutex;
    uint32_t apvtsTxDepth = 0;
    mutable std::mutex messageMutex;
    Snapshot messageState {};
    uint64_t messageSeq = 0;
    uint32_t messageRestoreGen = 1;
    uint64_t lastRestoreSeq = 0;
    uint64_t lastBindingEditSeq = 0;
    uint64_t lastDrainedAudioOpSeq = 0;
    std::array<uint64_t, sliderseq::maxTracks> messageSlotBaselineGen {};
    std::array<uint64_t, sliderseq::maxTracks> lastSyncedAudioHostSlotSeq {};
    std::array<uint64_t, sliderseq::maxTracks> messageHostSlotRecordSeq {};
    ApvtsSyncDelta pendingAudioCcApvtsDelta {};
    ApvtsSyncDelta inFlightApvtsPending {};
    bool hasPendingAudioCcApvtsDelta = false;
    std::atomic<bool> pendingAudioCcSyncFlag { false };
    std::atomic<uint64_t> apvtsWriteSeq { 0 };    // Seqlock: odd during plugin-initiated APVTS write, even when quiescent.
    std::atomic<uint64_t> publishedBulkSeq { 0 }; // Highest messageSeq whose bulk APVTS write requires matching audio snapshot.
    std::vector<UndoEntry> undoStack;
    std::vector<UndoEntry> redoStack;

    // Wait-free triple buffer for bulk UI -> Audio syncs.
    std::array<FullAudioState, 3> fullSyncSlots {};
    int writerSyncSlot = 1;
    int readerSyncSlot = 2;
    std::atomic<uint32_t> sharedSyncSlot { 0 };

    // Wait-free triple buffer for field-granular Audio -> UI recovery if audioToUiFifo overflows while editor is closed.
    std::array<AudioRecoveryOverlay, 3> audioRecoverySlots {};
    int audioRecWriterSlot = 1;
    int audioRecReaderSlot = 2;
    std::atomic<uint32_t> audioRecSharedSlot { 0 };

    // Lock-free SPSC operation FIFOs.
    static constexpr int kFifoCapacity = 512;
    juce::AbstractFifo uiToAudioFifo { kFifoCapacity };
    std::array<StateOp, kFifoCapacity> uiToAudioOps {};
    juce::AbstractFifo audioToUiFifo { kFifoCapacity };
    std::array<StateOp, kFifoCapacity> audioToUiOps {};

    // Audio-thread exclusive state (never touched by message thread except spareOutputBuffers under ping-pong state).
    FullAudioState audioState {};
    AudioRecoveryOverlay audioOverlay {};
    uint64_t audioOpSeq = 0;
    uint64_t lastGlobalAudioCcOpSeq = 0;
    uint32_t lastConsumedGlobalWbSeq = 0;
    std::array<std::array<uint64_t, kTrackHostParamCount>, sliderseq::maxTracks> lastTrackAudioCcOpSeq {};
    std::array<std::array<uint32_t, kTrackHostParamCount>, sliderseq::maxTracks> lastConsumedTrackWbSeq {};
    std::array<uint64_t, sliderseq::maxTracks> lastRetiredMsgSlotRecordSeq {};
    std::array<std::array<uint64_t, controlCount>, sliderseq::maxTracks> audioBindingOpSeq {};
    std::array<std::array<bool, controlCount>, sliderseq::maxTracks> audioToggleLastHigh {};
    std::array<uint8_t, 128> boundCcMask {};
    std::array<uint8_t, 128> boundNoteMask {};
    std::array<ActiveNote, 256> activeNotes {};
    size_t activeGeneratedNoteCount = 0;
    std::array<uint16_t, 16 * 128> passedThruHoldCount {};      // Upstream held Note Ons per (ch, note).
    std::array<uint16_t, 16 * 128> downstreamThruVoiceCount {}; // Currently sounding downstream thru voices per (ch, note).
    std::array<uint16_t, 16 * 128> suppressedThruReleases {};   // Pre-flushed upstream keys awaiting stale Note Off consumption.
    size_t activeDownstreamThruCount = 0;
    std::array<VoiceOwner, 16 * 128> voiceOwner {};
    std::array<uint8_t, 16> sustainPedalDown {};
    std::array<uint8_t, 16> sostenutoPedalDown {};
    std::array<uint8_t, 16 * 128> heldNoteControlTrack {}; // 0 = none, 1..16 = trackIndex+1 for HLD note release safety
    std::array<uint8_t, 16 * 128> heldNoteControlKind {};  // 1 = mute, 2 = solo
    std::array<uint8_t, 16 * 128> heldCcControlTrack {};   // 0 = none, 1..16 = trackIndex+1 for momentary CC HLD release safety
    std::array<uint8_t, 16 * 128> heldCcControlKind {};    // 1 = mute, 2 = solo
    std::array<uint8_t, 16 * 128> suppressedNotePickerReleases {}; // Matching Note Offs for LISTEN-captured keys
    std::array<uint16_t, 16 * 128> pendingNoteOffCounts {}; // Lossless per-(ch,note) deferred Note Off ledger
    size_t pendingNoteOffTotal = 0;
    uint16_t pendingSustainReleaseMask = 0u;
    uint16_t pendingSostenutoReleaseMask = 0u;
    std::array<PendingRelease, kPendingReleaseCapacity> pendingCriticalReleases {};
    size_t pendingReleaseCount = 0;
    std::array<std::array<CommittedOnsetKey, 64>, sliderseq::maxTracks> committedOnsets {};
    std::array<size_t, sliderseq::maxTracks> committedWriteCursor {};
    uint32_t transportGeneration = 1;
    std::array<sliderseq::OnsetEvent, 4096> onsetScratch {};
    juce::MidiBuffer outputMidi;
    juce::MidiBuffer compactMidi;
    std::array<juce::MidiBuffer, kSpareMidiPoolSize> spareOutputBuffers {};
    // Ping-pong ownership per spare slot: 0 = audio thread ready to use, 1 = non-RT timer owns to refill ensureSize.
    std::array<std::atomic<uint8_t>, kSpareMidiPoolSize> spareSlotNeedsRefill {};
    size_t sparePoolCursor = 0;
    std::array<const uint8_t*, kKnownLargePtrCount> knownLargeHostMidiPtrs {};
    size_t knownLargeWriteCursor = 0;
    double currentSampleRate = 44100.0;
    double lastBpm = 0.0;
    double expectedNextTick = 0.0;
    bool hasExpectedTick = false;
    int64_t expectedNextSamplePos = 0;
    bool hasExpectedSamplePos = false;
    bool wasPlaying = false;
    std::atomic<bool> pendingFlushOnNextBlock { false };

    struct AuditionVoice {
        bool active = false;
        int channel = 10;
        int note = 36;
        int remainingSamples = 0;
    };
    AuditionVoice auditionVoice {};
    static constexpr int kAuditionQueueCapacity = 8;
    juce::AbstractFifo auditionFifo { kAuditionQueueCapacity };
    std::array<uint32_t, kAuditionQueueCapacity> auditionQueue {};
    std::atomic<uint32_t> pendingAuditionOverflow { 0u };
    std::atomic<uint32_t> notePickerGenCounter { 0u };
    std::atomic<uint64_t> notePickerCaptureState { kCaptureNoNote };
    std::atomic<bool> audioBypassed { false };
    std::atomic<bool> allThruActive { false };

    std::atomic<int> learnTarget { -1 };
    std::atomic<bool> padControlEnabled { true };
    std::atomic<bool> noteLearnEnabled { false };
    std::atomic<int> learnTriggerMode { static_cast<int> (TriggerMode::toggle) };
    std::atomic<bool> hostPlaying { false }, hostPositionAvailable { false }, hostRecording { false };
    std::atomic<double> lastKnownBpm { 120.0 };
    std::atomic<int> lastTimeSigNum { 4 }, lastTimeSigDen { 4 };
    std::atomic<bool> lastHasValidLoop { false };
    std::atomic<double> lastLoopStartTick { 0.0 };
    std::atomic<unsigned long long> generatedNotes { 0 };
    std::atomic<uint64_t> version { 1 };
    std::array<std::atomic<int>, sliderseq::maxTracks> activeSteps {};

    // Declared LAST so timer stops cleanly before any member is destroyed.
    NonRtSyncTimer nonRtSyncTimer { *this };
};
