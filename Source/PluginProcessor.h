#pragma once

#include <juce_audio_processors/juce_audio_processors.h>
#include <array>
#include <atomic>
#include <compare>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include "SequencerEngine.h"

class SliderRhythmMidiProcessor final : public juce::AudioProcessor, private juce::Timer, private juce::TimeSliceClient {
public:
    static constexpr int kMaxSafeMidiMessageBytes = 16384;
    enum Control { slot, rate, velocity, groove, modAmount, mute, modMode, note, channel, length, grid, controlCount };
    struct Binding {
        int cc = -1;
        int channel = 0;
        bool operator== (const Binding&) const = default;
    };
    using BindingArray = std::array<std::array<Binding, controlCount>, sliderseq::maxTracks>;

    struct Snapshot {
        sliderseq::State sequence = sliderseq::makeDefaultState();
        BindingArray bindings {};
        bool playRecordedMidi = false;
    };

    SliderRhythmMidiProcessor();
    ~SliderRhythmMidiProcessor() override;

    void prepareToPlay (double sampleRate, int samplesPerBlock) override;
    void releaseResources() override {}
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
    void armMidiLearn (int track, Control control);
    void cancelMidiLearn() { learnTarget.store (-1, std::memory_order_release); }
    int getLearnTarget() const { return learnTarget.load (std::memory_order_acquire); }
    bool isHostPlaying() const { return hostPlaying.load (std::memory_order_relaxed); }
    bool hasHostPosition() const { return hostPositionAvailable.load (std::memory_order_relaxed); }
    bool isHostRecording() const { return hostRecording.load (std::memory_order_relaxed); }
    unsigned long long generatedNoteCount() const { return generatedNotes.load (std::memory_order_relaxed); }
    uint64_t stateVersion() const noexcept { return version.load (std::memory_order_acquire); }

private:
    struct FullAudioState {
        uint64_t seq = 0;
        sliderseq::RenderState sequence {};
        BindingArray bindings {};
    };

    // An editor revision wins over MIDI based on an older value of the same field.
    struct Revision {
        uint64_t editor = 0, midi = 0;
        auto operator<=> (const Revision&) const = default;
    };
    using Revisions = std::array<Revision, sliderseq::maxTracks * (9 + sliderseq::slotsPerTrack + controlCount)>;
    struct Frame {
        FullAudioState state;
        Revisions revisions;
    };
    // One writer and one reader each own a slot; the third slot transfers ownership.
    struct Mailbox {
        std::array<Frame, 3> slots {};
        unsigned writer = 1, reader = 2;
        std::atomic<unsigned> shared { 0 };
        void publish (const FullAudioState&, const Revisions&) noexcept;
        const Frame* take() noexcept;
    };

    struct ActiveNote {
        int trackIndex = 0;
        int channel = 10;
        int note = 36;
        double remainingSamples = 0.0;
        bool active = false;
    };

    static BusesProperties makeBusesProperties();
    static FullAudioState makeAudioState (const Snapshot& src, uint64_t seq) noexcept;

    void drainAudioToUiLocked();
    void publishFullStateLocked (const FullAudioState& before, bool restore = false);
    void publishMidiChanges() noexcept;
    void syncFromUi (juce::MidiBuffer& outMidi) noexcept;
    void flushTrackNotes (int trackIndex, int samplePos, juce::MidiBuffer& outMidi) noexcept;
    void flushAllActiveNotes (int samplePos, juce::MidiBuffer& outMidi) noexcept;
    void flushRemovedOrChangedTracks (const sliderseq::RenderState& before, const sliderseq::RenderState& after,
                                      int samplePos, juce::MidiBuffer& outMidi) noexcept;
    void advanceActiveNotes (int segStart, int dtSamples, bool inclusiveEnd, juce::MidiBuffer& outMidi) noexcept;
    void renderSegment (double segStartTick, int segStartSample, int segSamples, double ticksPerSample,
                        juce::MidiBuffer& outMidi) noexcept;
    void applyIncomingCC (int cc, int channel, int value, int samplePos, juce::MidiBuffer& outMidi) noexcept;
    void timerCallback() override;
    int useTimeSlice() override;
    void beginOutput (const juce::MidiBuffer& host) noexcept;
    void finishOutput (juce::MidiBuffer& host) noexcept;
    bool canAppend (int messageBytes) const noexcept;
    void releaseNote (ActiveNote&, int sample) noexcept;
    void forwardMidi (const juce::MidiMessageMetadata&, int numSamples) noexcept;
    void drainThruReleases (int sample) noexcept;
    void queueThruFlush() noexcept;
    void queueThruRelease (const juce::MidiMessageMetadata&, bool passthrough) noexcept;

    template<typename Sample> void renderBlock (juce::AudioBuffer<Sample>&, juce::MidiBuffer&);
    template<typename Sample> void renderBypassed (juce::AudioBuffer<Sample>&, juce::MidiBuffer&);

    // Message-thread authoritative state (never touched by audio thread).
    std::mutex messageMutex;
    Snapshot messageState {};
    uint64_t messageSeq = 0;

    Mailbox uiToAudio, audioToUi;
    Revisions messageRevisions {}, audioRevisions {};
    uint64_t midiRevision = 0;

    // Audio-thread exclusive state (never touched by message thread).
    FullAudioState audioState {};
    FullAudioState beforeMidi {};
    bool midiChanged = false;
    std::array<ActiveNote, 256> activeNotes {};
    std::array<sliderseq::OnsetEvent, 512> onsetScratch {};
    struct Spare {
        juce::MidiBuffer buffer;
        std::atomic<bool> needsRefill { false };
    };
    struct RefillThread : juce::TimeSliceThread {
        RefillThread() : TimeSliceThread ("MIDI buffer refill") { startThread(); }
    };
    juce::SharedResourcePointer<RefillThread> refillThread;
    static constexpr int kBufferBytes = 32768;
    std::array<Spare, 64> spares;
    size_t nextSpare = 0;
    Spare* readySpare = nullptr;
    int byteLimit = 0;
    juce::MidiBuffer outputMidi;
    struct ChannelHolds {
        std::array<uint16_t, 128> notes {}, pendingOffs {};
        std::array<bool, 2> pedals {}, pendingPedalUps {};
        bool pendingSoundOff = false;
    };
    std::array<ChannelHolds, 16> thruHolds {};
    bool hasThruReleases = false, wasThru = false;
    const bool logicAuHost;
    double currentSampleRate = 44100.0;
    double lastBpm = 0.0;
    double expectedNextTick = 0.0;
    bool hasExpectedTick = false;
    bool wasPlaying = false;
    std::atomic<bool> pendingFlushOnNextBlock { false };

    std::atomic<int> learnTarget { -1 };
    std::atomic<bool> hostPlaying { false }, hostPositionAvailable { false }, hostRecording { false };
    std::atomic<unsigned long long> generatedNotes { 0 };
    std::atomic<uint64_t> version { 1 };
    std::atomic<bool> pendingMidiDirty { false };
};
