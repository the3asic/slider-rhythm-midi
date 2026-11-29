#include "PluginEditor.h"
#include "DotMatrixFont.h"
#include "DrumMaps.h"
#include "MidiExporter.h"
#include "PatternPresets.h"
#include "TrackPresets.h"
#include <algorithm>
#include <atomic>
#include <cmath>
#include <mutex>

namespace {
constexpr int kHeaderHeight = 76;
constexpr int kMinPerformStripW = 214;
constexpr int kDefaultPerformStripW = 224;
constexpr int kMaxFourTrackStripW = 280;
constexpr int kCompactStripThresholdH = 540;
constexpr int kMinStripH = 440;
constexpr int kScrollBarH = 12;
constexpr int kMinLogicalW = 860;
constexpr int kMinLogicalH = 540;
constexpr int kMaxLogicalW = 2600;
constexpr int kMaxLogicalH = 1600;
constexpr int kDefaultLogicalH = 804;
constexpr int kGripReserveH = 18;
} // namespace

struct SliderRhythmMidiEditor::SharedAppState {
    const std::vector<trackpresets::Bank> factoryTrackBanks = trackpresets::factoryBanks();
    std::mutex prefsMutex;
    uiprefs::Settings sharedPrefs = uiprefs::load();
    std::vector<trackpresets::Bank> cachedUserTrackBanks = trackpresets::loadUserBanks();
    std::atomic<uint64_t> prefsGeneration { 1 };
    std::atomic<bool> verticalWheel { false };
    std::atomic<bool> horizontalWheel { false };

    SharedAppState() {
        verticalWheel.store (sharedPrefs.verticalWheelControls, std::memory_order_relaxed);
        horizontalWheel.store (sharedPrefs.horizontalWheelControls, std::memory_order_relaxed);
    }

    std::vector<trackpresets::Bank> userTrackBanks() {
        std::lock_guard<std::mutex> lock (prefsMutex);
        return cachedUserTrackBanks;
    }

    std::vector<trackpresets::Bank> reloadUserTrackBanks() {
        auto fresh = trackpresets::loadUserBanks();
        std::lock_guard<std::mutex> lock (prefsMutex);
        cachedUserTrackBanks = std::move (fresh);
        return cachedUserTrackBanks;
    }

    uiprefs::Settings currentPrefs() {
        std::lock_guard<std::mutex> lock (prefsMutex);
        return sharedPrefs;
    }

    uiprefs::Settings reloadFromDisk() {
        auto fresh = uiprefs::load();
        std::lock_guard<std::mutex> lock (prefsMutex);
        sharedPrefs = fresh;
        verticalWheel.store (sharedPrefs.verticalWheelControls, std::memory_order_relaxed);
        horizontalWheel.store (sharedPrefs.horizontalWheelControls, std::memory_order_relaxed);
        return sharedPrefs;
    }

    template <typename MutateFn>
    uiprefs::Settings updatePrefs (MutateFn&& mutate, bool* savedOk = nullptr) {
        std::lock_guard<std::mutex> lock (prefsMutex);
        bool ok = false;
        const auto next = uiprefs::updateAndSave (std::forward<MutateFn> (mutate), uiprefs::settingsFile(), &ok);
        if (savedOk != nullptr) *savedOk = ok;
        if (! ok)
            return sharedPrefs;
        sharedPrefs = next;
        verticalWheel.store (sharedPrefs.verticalWheelControls, std::memory_order_relaxed);
        horizontalWheel.store (sharedPrefs.horizontalWheelControls, std::memory_order_relaxed);
        prefsGeneration.fetch_add (1, std::memory_order_release);
        return sharedPrefs;
    }
};

// Clickable dot-matrix slot readout that opens the Fader Slot Map Editor popover.
class SlotDisplayButton final : public juce::Button {
public:
    explicit SlotDisplayButton (slidertheme::ThemeLookAndFeel& lnfIn)
        : juce::Button ("SlotDisplay"), lnf (lnfIn) {
        setWantsKeyboardFocus (false);
        setMouseClickGrabsKeyboardFocus (false);
        setTooltip ("Click to open Fader Slot Map (TOP/0 zones, 1-12 slots, beat picker, and reorder)");
    }

    bool keyPressed (const juce::KeyPress&) override { return false; }

    void setDisplayData (const juce::String& heroIn, const juce::String& subIn,
                         int badgeKindIn, bool dimmedIn, bool openHighlightIn) {
        if (hero == heroIn && sub == subIn && badgeKind == badgeKindIn
            && dimmed == dimmedIn && openHighlight == openHighlightIn)
            return;
        hero = heroIn;
        sub = subIn;
        badgeKind = badgeKindIn;
        dimmed = dimmedIn;
        openHighlight = openHighlightIn;
        repaint();
    }

    void paintButton (juce::Graphics& g, bool isHighlighted, bool isDown) override {
        const auto& p = lnf.currentPalette();
        const auto heroCol = dimmed ? p.lcdNeutral
                           : (badgeKind == 2 ? p.lcdCyan : p.lcdAccent);
        const auto subCol = dimmed ? p.lcdNeutral
                          : (badgeKind == 2 ? p.lcdCyan
                           : badgeKind == 1 ? p.lcdAccent : p.lcdNeutral);
        cache.paintSlot (g, getLocalBounds(), hero, sub, heroCol, subCol, sliderui::displayStyleFor (p));
        if (openHighlight || isHighlighted || isDown) {
            g.setColour (openHighlight ? p.orange : p.controlBorder.withAlpha (0.85f));
            g.drawRoundedRectangle (getLocalBounds().toFloat().reduced (0.5f), 2.0f, openHighlight ? 1.4f : 1.0f);
        }
    }

private:
    slidertheme::ThemeLookAndFeel& lnf;
    dotmatrix::CachedPanel cache;
    juce::String hero, sub;
    int badgeKind = 0;
    bool dimmed = false;
    bool openHighlight = false;
};

// Non-modal anchored popover frame inside RootCanvas.
// Never enters JUCE modal state and never captures keyboard focus, so Spacebar & DAW shortcuts always pass through
// AND live drag-and-drop from MacroEditorPopover onto TrackStrip controls works directly.
class SliderRhythmMidiEditor::FloatingPopoverFrame final : public juce::Component {
public:
    static constexpr int kShadowPad = 8;

    FloatingPopoverFrame (std::unique_ptr<juce::Component> innerIn, slidertheme::ThemeLookAndFeel& lnfIn)
        : lnf (lnfIn), inner (std::move (innerIn)) {
        setWantsKeyboardFocus (false);
        setMouseClickGrabsKeyboardFocus (false);
        if (inner != nullptr) {
            addAndMakeVisible (*inner);
            syncSizeFromInner();
        }
    }

    ~FloatingPopoverFrame() override {
        removeAllChildren();
        inner.reset();
    }

    bool keyPressed (const juce::KeyPress&) override { return false; }
    bool keyStateChanged (bool) override { return false; }

    bool hitTest (int x, int y) override {
        return inner != nullptr && inner->getBounds().contains (x, y);
    }

    void syncSizeFromInner() {
        if (inner == nullptr) return;
        const int cw = std::max (60, inner->getWidth());
        const int ch = std::max (60, inner->getHeight());
        setSize (cw + kShadowPad * 2, ch + kShadowPad * 2);
        inner->setBounds (kShadowPad, kShadowPad, cw, ch);
    }

    juce::Component* getInner() noexcept { return inner.get(); }

    void paint (juce::Graphics& g) override {
        if (inner == nullptr) return;
        const auto& p = lnf.currentPalette();
        const auto card = inner->getBounds().toFloat();
        const float shadowAlpha = p.isDark ? 0.36f : 0.16f;
        for (int i = 3; i >= 1; --i) {
            const float ex = static_cast<float> (i) * 2.0f;
            g.setColour (juce::Colours::black.withAlpha (shadowAlpha / static_cast<float> (i + 1)));
            g.fillRoundedRectangle (card.expanded (ex, ex).translated (0.0f, static_cast<float> (i)), 4.0f);
        }
    }

private:
    slidertheme::ThemeLookAndFeel& lnf;
    std::unique_ptr<juce::Component> inner;
};

// Flat, zero-drawer Track Strip:
// Every parameter for every track is directly visible and twiddlable in its own vertical column
// at both 1122x804 desktop and 860x540 compact laptop sizes (zero drawers, zero tabs, zero hidden scopes):
//   1. Track Title + M / S
//   2. NOTE (drag/type + visual 4x4 Pad/Keyboard picker) + CH
//   3. Performance Macro (unipolar knob + drag-to-bind crosshair + Edit Macro popover)
//   4. Tall Hero 3-Zone Fader + 4-corner clickable Routing (T:THRU / 0:BLK / 12Z / MID:GEN) + Clickable Dot-Matrix Slot Map trigger
//   5. 5-Segment Rate Bar
//   6. 1-Row Sound Shaping (VEL / MOD / AMT / SWG%)
//   7. Pattern Selector (flattened matching bank beats + Slots + Copy/Paste/Swap) + < > Shift + Undoable CLR Sxx
//   8. 2x3 Timing/Routing Grid (LEN / GRID / LOOP & GATE / CHOK / VSCL)
//   9. Pure Horizontal Left-to-Right Velocity-Bar Step Sequencer
class SliderRhythmMidiEditor::TrackStrip final : public juce::Component,
                                                 public juce::DragAndDropTarget {
public:
    std::function<bool(int, SliderRhythmMidiProcessor::Control)> onControlLearn;
    std::function<bool()> isPickingLearn;
    std::function<void(const juce::String&)> onTransientNotice;
    std::function<void()> onCancelLearn;
    std::function<void(int)> onSelectTrack;
    std::function<juce::Component*()> onRequestDialogParent;
    std::function<void(const sliderseq::Pattern&)> onCopyPattern;
    std::function<std::optional<sliderseq::Pattern>()> onGetClipboard;
    std::function<void()> onTracksModified;
    std::function<void()> onCloseAllNotePickers;
    std::function<void(int, juce::Component&)> onOpenNotePicker;
    std::function<void(int, juce::Component&)> onOpenMacroEditor;
    std::function<void(int, juce::Component&)> onOpenSlotMap;
    std::function<bool(int)> isMacroEditorOpenForTrack;
    std::function<bool(int)> isSlotMapOpenForTrack;
    std::function<void()> onMacroZonesUpdated;
    std::function<sliderui::NotePickerPopover::Mode()> getPreferredPickerMode;
    std::function<bool()> getPreferredPickerAudition;
    std::function<void(sliderui::NotePickerPopover::Mode, bool)> onPickerPrefsChanged;

    TrackStrip (SliderRhythmMidiProcessor& owner, int number,
                slidertheme::ThemeLookAndFeel& mainLnfIn,
                sliderui::ZoneFaderLookAndFeel& faderLnfIn,
                juce::SharedResourcePointer<SharedAppState> sharedIn,
                const SliderRhythmMidiProcessor::Snapshot& initialSnapshot)
        : processor (owner), index (number), mainLnf (mainLnfIn), faderLnf (faderLnfIn), shared (sharedIn),
          slotDisplayBtn (mainLnfIn), macroDragBadge (mainLnfIn, number, -1),
          shiftLeftBtn (sliderui::glyphs::Kind::chevronLeft, "Shift Left"),
          shiftRightBtn (sliderui::glyphs::Kind::chevronRight, "Shift Right") {
        setLookAndFeel (&mainLnf);
        setWantsKeyboardFocus (false);
        setMouseClickGrabsKeyboardFocus (false);
        auto bindWheel = [this] (sliderui::ControlSlider& comp, sliderui::ControlSlider::WheelMode mode) {
            comp.wheelMode = mode;
            comp.allowVerticalWheel = [this] { return shared->verticalWheel.load (std::memory_order_relaxed); };
            comp.allowHorizontalWheel = [this] { return shared->horizontalWheel.load (std::memory_order_relaxed); };
        };

        // 1. Track Title + M / S
        addAndMakeVisible (titleButton);
        titleButton.setTooltip ("12-slot Track Bank Preset selector, Rename, Duplicate, Move, and Remove Track");
        titleButton.onClick = [this] {
            if (handleNonLearnable ("Track Menu")) return;
            if (onSelectTrack) onSelectTrack (index);
            showTrackPresetAndOptionsMenu();
        };

        muteButton.interceptLearn = [this] { return intercept (SliderRhythmMidiProcessor::mute); };
        soloButton.interceptLearn = [this] { return intercept (SliderRhythmMidiProcessor::solo); };
        muteButton.getProperties().set ("style", "toggle");
        soloButton.getProperties().set ("style", "toggle");
        muteButton.setTooltip ("Mute track (mutes both generated patterns and live MIDI passthrough for this track)");
        soloButton.setTooltip ("Solo track (exclusive; Cmd/Ctrl+click for multi-track solo)");
        addAndMakeVisible (muteButton);
        addAndMakeVisible (soloButton);

        muteButton.onActivated = [this] (const juce::ModifierKeys&) {
            const auto current = processor.snapshot();
            const bool nextMuted = ! current->sequence.tracks[static_cast<size_t> (index)].muted;
            processor.setHostParamValue (index, "mute", nextMuted ? 1.0f : 0.0f);
            if (onTracksModified) onTracksModified();
        };
        soloButton.onActivated = [this] (const juce::ModifierKeys& mods) {
            if (mods.isCommandDown() || mods.isCtrlDown())
                processor.toggleTrackSoloAdditive (index);
            else
                processor.soloTrackExclusive (index);
            if (onTracksModified) onTracksModified();
        };

        // 2. NOTE (click -> 4x4 Drum Pads / Marked Keyboard picker; vertical drag -> sweep; right-click -> inline type) + CH
        noteBox.getProperties().set ("clickOpensPicker", true);
        noteBox.setSliderStyle (juce::Slider::LinearBarVertical);
        noteBox.setSliderSnapsToMousePosition (false);
        noteBox.setRange (0, 127, 1);
        noteBox.setVelocityBasedMode (false);
        noteBox.setMouseDragSensitivity (240);
        noteBox.textFromValueFunction = [] (double v) {
            const int n = std::clamp (static_cast<int> (std::lround (v)), 0, 127);
            return slidertheme::midiNoteName (n) + " " + juce::String (n);
        };
        noteBox.valueFromTextFunction = [this] (const juce::String& text) {
            return static_cast<double> (slidertheme::parseMidiNoteText (
                text, static_cast<int> (std::lround (noteBox.getValue()))));
        };
        noteBox.interceptLearn = [this] { return intercept (SliderRhythmMidiProcessor::note); };
        noteBox.onClickWithoutDrag = [this] {
            if (handleNonLearnable ("Note Picker")) return;
            if (onSelectTrack) onSelectTrack (index);
            if (onOpenNotePicker) onOpenNotePicker (index, noteBox);
        };
        noteBox.onRightClick = [this] {
            if (handleNonLearnable ("Note Entry")) return;
            if (onSelectTrack) onSelectTrack (index);
            noteBox.showTextBox();
        };
        noteBox.setTooltip ("Track MIDI Note (click for Drum Pads / Keyboard picker, drag vertically to sweep, right-click to type e.g. C1 or 36)");
        bindWheel (noteBox, sliderui::ControlSlider::WheelMode::discreteStep);
        noteBox.onValueChange = [this] {
            if (suppressCallbacks) return;
            SliderRhythmMidiProcessor::StateOp op;
            op.kind = SliderRhythmMidiProcessor::OpKind::setMidiNote;
            op.track = index;
            op.arg0 = static_cast<int> (std::lround (noteBox.getValue()));
            processor.applyUiOp (op);
            if (onTracksModified) onTracksModified();
        };
        noteBox.syncPickerLabelMode();
        addAndMakeVisible (noteBox);

        channelBox.getProperties().set ("clickOpensPicker", true);
        channelBox.setSliderStyle (juce::Slider::LinearBarVertical);
        channelBox.setSliderSnapsToMousePosition (false);
        channelBox.setRange (1, 16, 1);
        channelBox.setVelocityBasedMode (false);
        channelBox.setMouseDragSensitivity (160);
        channelBox.interceptLearn = [this] { return intercept (SliderRhythmMidiProcessor::channel); };
        channelBox.onClickWithoutDrag = [this] {
            if (handleNonLearnable ("MIDI Channel")) return;
            if (onSelectTrack) onSelectTrack (index);
            showChannelMenu();
        };
        channelBox.onRightClick = [this] { if (! handleNonLearnable ("MIDI Channel")) showChannelMenu(); };
        channelBox.setTooltip ("Track MIDI Channel (click to pick 1-16 or apply to all tracks; drag vertically to sweep)");
        bindWheel (channelBox, sliderui::ControlSlider::WheelMode::discreteStep);
        channelBox.onValueChange = [this] {
            if (suppressCallbacks) return;
            SliderRhythmMidiProcessor::StateOp op;
            op.kind = SliderRhythmMidiProcessor::OpKind::setMidiChannel;
            op.track = index;
            op.arg0 = static_cast<int> (std::lround (channelBox.getValue()));
            processor.applyUiOp (op);
            if (onTracksModified) onTracksModified();
        };
        channelBox.syncPickerLabelMode();
        addAndMakeVisible (channelBox);

        // 3. Hero 3-Zone Fader + Corner Routing (T:THRU / 0:MUTE / SEQ) + Clickable Dot-Matrix Slot Map trigger
        for (auto* b : { &topRouteBtn, &botRouteBtn, &midRouteBtn }) {
            b->getProperties().set ("style", "command");
            addAndMakeVisible (*b);
        }
        topRouteBtn.setTooltip ("Top End-Zone mode (above active slots): THRU / MUTE / OFF");
        botRouteBtn.setTooltip ("Bottom 0 End-Zone mode: MUTE / THRU / OFF");
        midRouteBtn.setTooltip ("Middle fader slots: SEQ (sequencer replaces live input) or SEQ+IN (layers sequencer + live input)");

        topRouteBtn.onClick = [this] { if (! handleNonLearnable ("Top End-Zone")) showTopModeMenu(); };
        botRouteBtn.onClick = [this] { if (! handleNonLearnable ("Bottom End-Zone")) showBottomModeMenu(); };
        slotDisplayBtn.onClick = [this] {
            if (handleNonLearnable ("Slot Map")) return;
            if (onSelectTrack) onSelectTrack (index);
            if (onOpenSlotMap) onOpenSlotMap (index, slotDisplayBtn);
        };
        addAndMakeVisible (slotDisplayBtn);
        midRouteBtn.onClick = [this] {
            if (handleNonLearnable ("Mid Routing")) return;
            if (onSelectTrack) onSelectTrack (index);
            const auto snap = processor.snapshot();
            const auto cur = snap->sequence.tracks[static_cast<size_t> (index)].midMode;
            processor.setTrackMidMode (index, cur == sliderseq::MidRouteMode::gen
                ? sliderseq::MidRouteMode::genPlusThru : sliderseq::MidRouteMode::gen);
            if (onTracksModified) onTracksModified();
        };

        slot.setSliderStyle (juce::Slider::LinearVertical);
        slot.setLookAndFeel (&faderLnf);
        slot.setTextBoxStyle (juce::Slider::NoTextBox, false, 0, 0);
        slot.setRange (0, 13, 1);
        slot.setDoubleClickReturnValue (true, static_cast<double> (sliderseq::defaultTrackSlot));
        slot.setTooltip ("Pattern Slot Fader (0 = Bottom Zone, 1..N = Rhythm Slots, T = Top Zone; right-click to open Slot Map)");
        slot.interceptLearn = [this] { return intercept (SliderRhythmMidiProcessor::slot); };
        slot.onRightClick = [this] {
            if (handleNonLearnable ("Slot Map")) return;
            if (onSelectTrack) onSelectTrack (index);
            if (onOpenSlotMap) onOpenSlotMap (index, slotDisplayBtn);
        };
        bindWheel (slot, sliderui::ControlSlider::WheelMode::discreteStep);
        slot.onDragStart = [this] {
            slotDragging = true;
            if (onSelectTrack) onSelectTrack (index);
            if (auto* p = processor.parameters().getParameter (SliderRhythmMidiProcessor::paramId (index, "slot")))
                p->beginChangeGesture();
        };
        slot.onDragEnd = [this] {
            if (slotDragging) {
                slotDragging = false;
                if (auto* p = processor.parameters().getParameter (SliderRhythmMidiProcessor::paramId (index, "slot")))
                    p->endChangeGesture();
            }
        };
        slot.onValueChange = [this] {
            if (suppressCallbacks) return;
            const int v = static_cast<int> (std::lround (slot.getValue()));
            processor.setHostParamValue (index, "slot", static_cast<float> (v), ! slotDragging);
            if (onTracksModified) onTracksModified();
        };
        addAndMakeVisible (slot);

        // 4. 5-segment Rate Bar + Performance Macro
        for (int i = 0; i < 5; ++i) {
            auto& btn = rateButtons[static_cast<size_t> (i)];
            btn.setButtonText (sliderui::kRateLabels[static_cast<size_t> (i)]);
            btn.getProperties().set ("style", "segment");
            btn.setTooltip ("Playback clock division: " + juce::String (sliderui::kRateLabels[static_cast<size_t> (i)]));
            btn.interceptLearn = [this] { return intercept (SliderRhythmMidiProcessor::rate); };
            btn.onActivated = [this, i] (const juce::ModifierKeys&) {
                if (onSelectTrack) onSelectTrack (index);
                processor.setHostParamValue (index, "rate", static_cast<float> (i));
                if (onTracksModified) onTracksModified();
            };
            addAndMakeVisible (btn);
        }

        macroDial.setSliderStyle (juce::Slider::RotaryHorizontalVerticalDrag);
        macroDial.setTextBoxStyle (juce::Slider::NoTextBox, false, 0, 0);
        macroDial.setRange (0, 100, 1);
        macroDial.setDoubleClickReturnValue (true, 0.0);
        macroDial.setTooltip ("Per-track Unipolar Performance Macro knob (0-100%, MIDI-learnable & DAW-automatable; double-click resets to 0%)");
        macroDial.interceptLearn = [this] { return intercept (SliderRhythmMidiProcessor::macro); };
        bindWheel (macroDial, sliderui::ControlSlider::WheelMode::continuousKnob);
        addAndMakeVisible (macroDial);
        macroAttachment = std::make_unique<sliderui::GestureSafeSliderAttachment> (
            processor.parameters(), SliderRhythmMidiProcessor::paramId (index, "macro"), macroDial);
        macroDial.onValueChange = [this] {
            if (suppressCallbacks) return;
            refreshLiveVisuals();
        };

        macroDragBadge.setTooltip ("Drag onto VEL / DEPTH / SWG / GATE / LOOP / RATE / VEL % / SLOT on this track to bind a Macro zone immediately");
        addAndMakeVisible (macroDragBadge);

        editMacroBtn.getProperties().set ("style", "command");
        editMacroBtn.setButtonText ("EDIT MACRO");
        editMacroBtn.setTooltip ("Open Macro Zone Editor (1-8 custom 0-100% range zones with deadzones & drag-to-bind)");
        editMacroBtn.onClick = [this] {
            if (handleNonLearnable ("Edit Macro")) return;
            if (onSelectTrack) onSelectTrack (index);
            if (onOpenMacroEditor) onOpenMacroEditor (index, editMacroBtn);
        };
        addAndMakeVisible (editMacroBtn);

        // 5. 1-Row Sound Shaping (VEL / MOD / DEPTH / SWG%) — directly twiddlable, live-updates step velocity bars!
        auto initKnob = [&] (sliderui::ControlSlider& dial, const juce::String& tip, SliderRhythmMidiProcessor::Control ctrl, double minV, double maxV, double defV) {
            dial.setSliderStyle (juce::Slider::RotaryHorizontalVerticalDrag);
            dial.setTextBoxStyle (juce::Slider::NoTextBox, false, 0, 0);
            dial.setRange (minV, maxV, 1.0);
            dial.setDoubleClickReturnValue (true, defV);
            dial.setTooltip (tip);
            dial.interceptLearn = [this, ctrl] { return intercept (ctrl); };
            bindWheel (dial, sliderui::ControlSlider::WheelMode::continuousKnob);
            dial.onValueChange = [this] {
                if (suppressCallbacks) return;
                refreshLiveVisuals();
            };
            addAndMakeVisible (dial);
        };
        initKnob (velocityDial, "Track Velocity (1-127; live-scaled onto step bars below)", SliderRhythmMidiProcessor::velocity, 1.0, 127.0, 100.0);
        initKnob (modAmtDial, "Velocity Modulation Depth (0-100%, default OFF; live curve shown inside step bars)", SliderRhythmMidiProcessor::modAmount, 0.0, 100.0, 0.0);
        initKnob (swingDial, "Per-track Swing % (0-100%, default 100%; scales Global Swing)", SliderRhythmMidiProcessor::groove, 0.0, 100.0, 100.0);

        velocityAttachment = std::make_unique<sliderui::GestureSafeSliderAttachment> (
            processor.parameters(), SliderRhythmMidiProcessor::paramId (index, "velocity"), velocityDial);
        modAmtAttachment = std::make_unique<sliderui::GestureSafeSliderAttachment> (
            processor.parameters(), SliderRhythmMidiProcessor::paramId (index, "mod_amt"), modAmtDial);
        swingAttachment = std::make_unique<sliderui::GestureSafeSliderAttachment> (
            processor.parameters(), SliderRhythmMidiProcessor::paramId (index, "groove"), swingDial);

        modShapeBtn.getProperties().set ("dropdown", true);
        modShapeBtn.getProperties().set ("style", "command");
        modShapeBtn.interceptLearn = [this] { return intercept (SliderRhythmMidiProcessor::modMode); };
        modShapeBtn.setTooltip ("Velocity modulation curve shape (RAMP UP / RAMP DN / COS 8 / COS 16 / RANDOM)");
        modShapeBtn.onActivated = [this] (const juce::ModifierKeys&) {
            if (onSelectTrack) onSelectTrack (index);
            showModShapeMenu();
        };
        addAndMakeVisible (modShapeBtn);

        // 6. Pattern Bar (Beat selector + Shift chevrons + Undoable CLR Sxx)
        patternNameBtn.getProperties().set ("dropdown", true);
        patternNameBtn.getProperties().set ("alignLeft", true);
        patternNameBtn.getProperties().set ("style", "command");
        patternNameBtn.setTooltip ("Choose a beat preset for this slot, Copy/Paste slot, or Save Beat As");
        patternNameBtn.onClick = [this] {
            if (handleNonLearnable ("Beat Selector")) return;
            if (onSelectTrack) onSelectTrack (index);
            showPatternMenu();
        };
        addAndMakeVisible (patternNameBtn);

        shiftLeftBtn.setTooltip ("Rotate steps left by 1 step (Undoable)");
        shiftLeftBtn.onClick = [this] { rotateActivePattern (-1); };
        addAndMakeVisible (shiftLeftBtn);

        shiftRightBtn.setTooltip ("Rotate steps right by 1 step (Undoable)");
        shiftRightBtn.onClick = [this] { rotateActivePattern (+1); };
        addAndMakeVisible (shiftRightBtn);

        clearBtn.getProperties().set ("style", "command");
        clearBtn.setTooltip ("Clear all steps in the named slot (Undoable; never fires during MIDI Learn picking)");
        clearBtn.onClick = [this] { clearCurrentSlotUndoable(); };
        addAndMakeVisible (clearBtn);

        // 7. 2x3 Timing & Fine Routing Controls (LEN / GRID / LOOP & GATE / CHOKE / VEL %)
        lenBox.setSliderStyle (juce::Slider::LinearBarVertical);
        lenBox.setSliderSnapsToMousePosition (false);
        lenBox.setRange (1, 64, 1);
        lenBox.setValue (16, juce::dontSendNotification);
        lenBox.setVelocityBasedMode (false);
        lenBox.setMouseDragSensitivity (160);
        lenBox.interceptLearn = [this] { return intercept (SliderRhythmMidiProcessor::length); };
        lenBox.setTooltip ("Active step length of editing pattern (1..grid)");
        bindWheel (lenBox, sliderui::ControlSlider::WheelMode::discreteStep);
        lenBox.onValueChange = [this] {
            if (suppressCallbacks) return;
            SliderRhythmMidiProcessor::StateOp op;
            op.kind = SliderRhythmMidiProcessor::OpKind::setPatternLength;
            op.track = index;
            op.slotIndex = resolvedEditSlotIdx;
            op.arg0 = static_cast<int> (std::lround (lenBox.getValue()));
            processor.applyUiOp (op);
            if (onTracksModified) onTracksModified();
        };
        addAndMakeVisible (lenBox);

        gridBtn.getProperties().set ("plainText", true);
        gridBtn.getProperties().set ("dropdown", true);
        gridBtn.interceptLearn = [this] { return intercept (SliderRhythmMidiProcessor::grid); };
        gridBtn.setTooltip ("Pattern step grid size (12 / 16 / 32 / 48 / 64; preserves step subdivision)");
        gridBtn.onActivated = [this] (const juce::ModifierKeys&) {
            if (onSelectTrack) onSelectTrack (index);
            showGridMenu();
        };
        addAndMakeVisible (gridBtn);

        loopBox.setSliderStyle (juce::Slider::LinearBarVertical);
        loopBox.setSliderSnapsToMousePosition (false);
        loopBox.setRange (0, 64, 1);
        loopBox.setVelocityBasedMode (false);
        loopBox.setMouseDragSensitivity (180);
        loopBox.setDoubleClickReturnValue (true, 0.0);
        loopBox.interceptLearn = [this] { return handleNonLearnable ("Loop Cap"); };
        loopBox.onRightClick = [this] { if (! handleNonLearnable ("Loop Cap")) showLoopMenu(); };
        loopBox.setTooltip ("Non-destructive track Loop Steps cap (OFF or 1..64; right-click for presets)");
        bindWheel (loopBox, sliderui::ControlSlider::WheelMode::discreteStep);
        addAndMakeVisible (loopBox);
        loopAttachment = std::make_unique<sliderui::GestureSafeSliderAttachment> (
            processor.parameters(), SliderRhythmMidiProcessor::paramId (index, "loop_steps"), loopBox);
        // Install custom "OFF" formatter AFTER SliderAttachment (which binds default integer text from APVTS).
        loopBox.textFromValueFunction = [] (double v) {
            const int n = std::clamp (static_cast<int> (std::lround (v)), 0, 64);
            return n == 0 ? juce::String ("OFF") : juce::String (n);
        };
        loopBox.valueFromTextFunction = [] (const juce::String& text) {
            const auto up = text.trim().toUpperCase();
            if (up == "OFF" || up.isEmpty()) return 0.0;
            return static_cast<double> (std::clamp (up.getIntValue(), 0, 64));
        };
        loopBox.updateText();
        loopBox.onValueChange = [this] {
            if (suppressCallbacks) return;
            refreshLiveVisuals();
        };

        gateBox.setSliderStyle (juce::Slider::LinearBarVertical);
        gateBox.setSliderSnapsToMousePosition (false);
        gateBox.setRange (0, static_cast<int> (sliderui::kGateTicks.size()) - 1, 1);
        gateBox.setVelocityBasedMode (false);
        gateBox.setMouseDragSensitivity (110);
        gateBox.setDoubleClickReturnValue (true, 2.0);
        gateBox.textFromValueFunction = [] (double v) {
            const int idx = std::clamp (static_cast<int> (std::lround (v)), 0, static_cast<int> (sliderui::kGateShortLabels.size()) - 1);
            return juce::String (sliderui::kGateShortLabels[static_cast<size_t> (idx)]);
        };
        gateBox.valueFromTextFunction = [this] (const juce::String& text) {
            const auto norm = text.trim().removeCharacters (" ").toUpperCase();
            for (size_t i = 0; i < sliderui::kGateShortLabels.size(); ++i) {
                if (norm == juce::String (sliderui::kGateShortLabels[i]).toUpperCase())
                    return static_cast<double> (i);
            }
            // Accept bare denominator shorthand (e.g. "8" -> "1/8", "48" -> "1/48"); preserve current value on invalid text.
            for (size_t i = 0; i < sliderui::kGateShortLabels.size(); ++i) {
                const auto lbl = juce::String (sliderui::kGateShortLabels[i]).toUpperCase();
                if (lbl.startsWith ("1/") && norm == lbl.substring (2))
                    return static_cast<double> (i);
            }
            return gateBox.getValue();
        };
        gateBox.interceptLearn = [this] { return handleNonLearnable ("Gate Length"); };
        gateBox.onRightClick = [this] { if (! handleNonLearnable ("Gate Length")) showGateMenu(); };
        gateBox.setTooltip ("Generated note gate length (1/96 .. 1/4; right-click for menu)");
        bindWheel (gateBox, sliderui::ControlSlider::WheelMode::discreteStep);
        gateBox.onValueChange = [this] {
            if (suppressCallbacks) return;
            const int idx = std::clamp (static_cast<int> (std::lround (gateBox.getValue())),
                                        0, static_cast<int> (sliderui::kGateTicks.size()) - 1);
            SliderRhythmMidiProcessor::StateOp op;
            op.kind = SliderRhythmMidiProcessor::OpKind::setGateTicks;
            op.track = index;
            op.darg = sliderui::kGateTicks[static_cast<size_t> (idx)];
            processor.applyUiOp (op);
            if (onTracksModified) onTracksModified();
        };
        addAndMakeVisible (gateBox);

        chokeBtn.getProperties().set ("plainText", true);
        chokeBtn.getProperties().set ("dropdown", true);
        chokeBtn.setTooltip ("Choke targets suppressed when this track triggers (e.g. Open HH chokes Closed HH)");
        chokeBtn.onClick = [this] {
            if (handleNonLearnable ("Choke Targets")) return;
            if (onSelectTrack) onSelectTrack (index);
            showChokeMenu();
        };
        addAndMakeVisible (chokeBtn);

        velScaleBox.setSliderStyle (juce::Slider::LinearBarVertical);
        velScaleBox.setSliderSnapsToMousePosition (false);
        velScaleBox.setRange (10, 200, 1);
        velScaleBox.setVelocityBasedMode (false);
        velScaleBox.setMouseDragSensitivity (180);
        velScaleBox.setDoubleClickReturnValue (true, 100.0);
        velScaleBox.textFromValueFunction = [] (double v) {
            return juce::String (std::clamp (static_cast<int> (std::lround (v)), 10, 200)) + "%";
        };
        velScaleBox.valueFromTextFunction = [] (const juce::String& text) {
            return static_cast<double> (std::clamp (text.retainCharacters ("0123456789").getIntValue(), 10, 200));
        };
        velScaleBox.interceptLearn = [this] { return handleNonLearnable ("Velocity Scale"); };
        velScaleBox.setTooltip ("Per-slot velocity scale (10-200%, multiplies Track Velocity)");
        bindWheel (velScaleBox, sliderui::ControlSlider::WheelMode::continuousKnob);
        velScaleBox.onValueChange = [this] {
            if (suppressCallbacks) return;
            SliderRhythmMidiProcessor::StateOp op;
            op.kind = SliderRhythmMidiProcessor::OpKind::setPatternVelocityScale;
            op.track = index;
            op.slotIndex = resolvedEditSlotIdx;
            op.darg = std::clamp (velScaleBox.getValue() / 100.0, 0.1, 2.0);
            processor.applyUiOp (op);
            refreshLiveVisuals();
        };
        addAndMakeVisible (velScaleBox);

        // 8. Pure Horizontal Left-to-Right Velocity-Bar Step Sequencer
        stepGrid.canStartGesture = [this] { return ! handleNonLearnable ("Step Grid"); };
        stepGrid.onDragBegin = [this] {
            if (onSelectTrack) onSelectTrack (index);
            dragPinnedSlotIdx = resolvedEditSlotIdx;
            dragBeforeSnap = *processor.snapshot();
        };
        stepGrid.onStepChanged = [this] (int stepIdx, bool newState) {
            const int targetSlot = (dragPinnedSlotIdx >= 0) ? dragPinnedSlotIdx : resolvedEditSlotIdx;
            SliderRhythmMidiProcessor::StateOp op;
            op.kind = SliderRhythmMidiProcessor::OpKind::setStep;
            op.track = index;
            op.slotIndex = targetSlot;
            op.arg0 = stepIdx;
            op.barg = newState;
            processor.applyUiOp (op);
        };
        stepGrid.onDragEnd = [this] {
            const int targetSlot = (dragPinnedSlotIdx >= 0) ? dragPinnedSlotIdx : resolvedEditSlotIdx;
            dragPinnedSlotIdx = -1;
            if (dragBeforeSnap.has_value()) {
                const auto afterSnap = processor.snapshot();
                processor.recordUndoTransition (
                    "Edit T" + std::to_string (index + 1) + " S" + std::to_string (targetSlot + 1) + " Steps",
                    SliderRhythmMidiProcessor::UndoScope::patternSlot,
                    index, targetSlot, *dragBeforeSnap, *afterSnap);
                dragBeforeSnap.reset();
            }
            if (onTracksModified) onTracksModified();
        };
        stepGrid.onRightClick = [this] {
            if (handleNonLearnable ("Step Menu")) return;
            showStepQuickMenu();
        };
        addAndMakeVisible (stepGrid);

        sendLookAndFeelChange();
        sliderui::disableKeyboardFocusTree (*this);
        applyTheme (initialSnapshot, false);
    }

    ~TrackStrip() override {
        if (slotDragging) {
            slotDragging = false;
            if (auto* p = processor.parameters().getParameter (SliderRhythmMidiProcessor::paramId (index, "slot")))
                p->endChangeGesture();
        }
        if (activeDialog != nullptr)
            activeDialog->exitModalState (0);
        macroAttachment.reset();
        velocityAttachment.reset();
        modAmtAttachment.reset();
        swingAttachment.reset();
        loopAttachment.reset();
        slot.setLookAndFeel (nullptr);
        setLookAndFeel (nullptr);
    }

    bool keyPressed (const juce::KeyPress&) override { return false; }
    bool keyStateChanged (bool) override { return false; }

    juce::Component* getMacroDialComponent() noexcept { return &macroDial; }
    juce::Component* getMacroDragBadgeComponent() noexcept { return &macroDragBadge; }
    juce::Component* getSlotFaderComponent() noexcept { return &slot; }
    juce::Component* getSlotDisplayComponent() noexcept { return &slotDisplayBtn; }

    std::unique_ptr<sliderui::MacroEditorPopover> createMacroEditorComponent() {
        const auto snap = processor.snapshot();
        if (index >= snap->sequence.trackCount) return nullptr;
        auto editorPop = std::make_unique<sliderui::MacroEditorPopover> (processor, mainLnf, index);
        juce::Component::SafePointer<TrackStrip> safe (this);
        editorPop->onZonesChanged = [safe] {
            if (safe == nullptr) return;
            if (safe->onTracksModified) safe->onTracksModified();
        };
        return editorPop;
    }

    std::unique_ptr<sliderui::SlotMapPopover> createSlotMapComponent() {
        const auto snap = processor.snapshot();
        if (index >= snap->sequence.trackCount) return nullptr;
        auto pop = std::make_unique<sliderui::SlotMapPopover> (processor, mainLnf, index, shared->factoryTrackBanks);
        juce::Component::SafePointer<TrackStrip> safe (this);
        pop->onSlotsChanged = [safe] {
            if (safe == nullptr) return;
            if (safe->onTracksModified) safe->onTracksModified();
        };
        pop->onCopyPattern = [safe] (const sliderseq::Pattern& pat) {
            if (safe != nullptr && safe->onCopyPattern) safe->onCopyPattern (pat);
        };
        pop->onGetClipboard = [safe] () -> std::optional<sliderseq::Pattern> {
            return (safe != nullptr && safe->onGetClipboard) ? safe->onGetClipboard() : std::nullopt;
        };
        return pop;
    }

    bool isInterestedInDragSource (const SourceDetails& details) override {
        int srcTrack = -1, srcZone = -1;
        return sliderui::MacroDragBadge::parseDragPayload (details.description, srcTrack, srcZone)
            && srcTrack == index;
    }

    void itemDragEnter (const SourceDetails& details) override {
        int srcTrack = -1, srcZone = -1;
        if (! sliderui::MacroDragBadge::parseDragPayload (details.description, srcTrack, srcZone) || srcTrack != index)
            return;
        macroDragActive = true;
        macroDragZoneIdx = srcZone;
        hoveredDropTarget = macroTargetAtPoint (details.localPosition);
        repaint();
    }

    void itemDragMove (const SourceDetails& details) override {
        const auto next = macroTargetAtPoint (details.localPosition);
        if (next != hoveredDropTarget || ! macroDragActive) {
            macroDragActive = true;
            hoveredDropTarget = next;
            repaint();
        }
    }

    void itemDragExit (const SourceDetails&) override {
        macroDragActive = false;
        macroDragZoneIdx = -1;
        hoveredDropTarget.reset();
        repaint();
    }

    void itemDropped (const SourceDetails& details) override {
        int srcTrack = -1, srcZone = -1;
        const bool ok = sliderui::MacroDragBadge::parseDragPayload (details.description, srcTrack, srcZone)
                     && srcTrack == index;
        const auto tgt = ok ? macroTargetAtPoint (details.localPosition) : std::nullopt;
        macroDragActive = false;
        macroDragZoneIdx = -1;
        hoveredDropTarget.reset();
        if (tgt.has_value())
            bindMacroTargetFromDrop (srcZone, *tgt);
        repaint();
    }

    std::unique_ptr<sliderui::NotePickerPopover> createNotePickerComponent() {
        const auto snap = processor.snapshot();
        if (index >= snap->sequence.trackCount) return nullptr;
        const auto initMode = getPreferredPickerMode ? getPreferredPickerMode() : sliderui::NotePickerPopover::Mode::pads;
        const bool initAud = getPreferredPickerAudition ? getPreferredPickerAudition() : true;
        auto picker = std::make_unique<sliderui::NotePickerPopover> (
            processor, mainLnf, index, initMode, initAud);
        juce::Component::SafePointer<TrackStrip> safe (this);
        picker->onNoteSelected = [safe] (int newNote) {
            if (safe == nullptr) return;
            const int t = safe->index;
            const int clamped = std::clamp (newNote, 0, 127);
            const auto live = safe->processor.snapshot();
            if (t >= live->sequence.trackCount) return;
            // Clicking the already-selected note only auditions; never push an empty Undo item or wipe Redo!
            if (live->sequence.tracks[static_cast<size_t> (t)].midiNote == clamped) return;
            safe->processor.editUndoable ("Set T" + std::to_string (t + 1) + " Note " + slidertheme::midiNoteName (clamped).toStdString(),
                                          SliderRhythmMidiProcessor::UndoScope::trackMidiNote, t, 0,
                                          [t, clamped] (auto& s) {
                s.sequence.tracks[static_cast<size_t> (t)].midiNote = clamped;
            });
            if (safe->onTracksModified) safe->onTracksModified();
        };
        picker->onListenStarted = [safe] {
            if (safe != nullptr && safe->onCancelLearn)
                safe->onCancelLearn();
        };
        picker->onPrefsChanged = [safe] (sliderui::NotePickerPopover::Mode m, bool aud) {
            if (safe != nullptr && safe->onPickerPrefsChanged)
                safe->onPickerPrefsChanged (m, aud);
        };
        return picker;
    }

    void rethemeOpenDialog() {
        if (activeDialog != nullptr) {
            activeDialog->setLookAndFeel (&mainLnf);
            activeDialog->repaint();
        }
    }

    void applyTheme (const SliderRhythmMidiProcessor::Snapshot& snap, bool isFocused) {
        const auto& p = mainLnf.currentPalette();
        macroDial.setColour (juce::Slider::rotarySliderFillColourId, p.orange);
        velocityDial.setColour (juce::Slider::rotarySliderFillColourId, p.orange);
        modAmtDial.setColour (juce::Slider::rotarySliderFillColourId, p.orange);
        swingDial.setColour (juce::Slider::rotarySliderFillColourId, p.cyan);
        for (auto* dragBox : { &noteBox, &channelBox, &lenBox, &loopBox, &gateBox, &velScaleBox }) {
            dragBox->applyThemeColourSafe (juce::Slider::trackColourId, juce::Colours::transparentBlack);
            dragBox->applyThemeColourSafe (juce::Slider::backgroundColourId, juce::Colours::transparentBlack);
            dragBox->applyThemeColourSafe (juce::Slider::textBoxTextColourId, p.ink);
            dragBox->applyThemeColourSafe (juce::Slider::textBoxBackgroundColourId, juce::Colours::transparentBlack);
            dragBox->applyThemeColourSafe (juce::Slider::textBoxOutlineColourId, juce::Colours::transparentBlack);
        }
        rethemeOpenDialog();
        refresh (snap, isFocused);
    }

    void updatePlayhead() {
        const int nowStep = (isAudible && playingMatchesEditing) ? processor.getActiveStep (index) : -1;
        stepGrid.setPlayheadOnly (nowStep);
    }

    void setGlobalSwingVisual (int globalSwing) {
        if (cachedGlobalSwing == globalSwing) return;
        cachedGlobalSwing = globalSwing;
        repaint (0, soundRowY, getWidth(), std::max (46, patRowY - soundRowY));
    }

    void refreshLiveVisuals() {
        const auto snap = processor.snapshot();
        if (index >= snap->sequence.trackCount) return;
        sliderseq::Track preview = snap->sequence.tracks[static_cast<size_t> (index)];
        preview.macroValue = static_cast<int> (std::lround (macroDial.getValue()));
        preview.velocity = std::clamp (static_cast<int> (std::lround (velocityDial.getValue())), 1, 127);
        preview.modAmount = std::clamp (static_cast<int> (std::lround (modAmtDial.getValue())), 0, 100);
        preview.groove = std::clamp (static_cast<int> (std::lround (swingDial.getValue())), 0, 100);
        preview.loopStepsOverride = std::clamp (static_cast<int> (std::lround (loopBox.getValue())), 0, 64);
        auto& pat = preview.patterns[static_cast<size_t> (resolvedEditSlotIdx)];
        pat.velocityScale = static_cast<float> (std::clamp (velScaleBox.getValue() / 100.0, 0.1, 2.0));

        cachedTrack = preview;
        cachedVelScale = pat.velocityScale;
        cachedEffTrack = sliderseq::computeEffectiveTrackForPattern (preview, pat);
        cachedEffSlot = sliderseq::resolveEffectiveTrackSlot (preview);
        cachedVelVal = preview.velocity;
        cachedModAmtVal = preview.modAmount;
        cachedSwgVal = preview.groove;
        cachedGlobalSwing = snap->sequence.globalSwing;
        cachedMacroStatus = sliderui::formatMacroStatus (preview, pat, cachedMacroColourKind);
        refreshMacroButtonVisual (preview);

        const int nowStep = (isAudible && playingMatchesEditing) ? processor.getActiveStep (index) : -1;
        stepGrid.setPatternData (preview, resolvedEditSlotIdx, nowStep, isAudible, mainLnf.currentPalette(), mainLnf.getUiScale(), cachedParkedBadge);
        repaint();
    }

    void refresh (const SliderRhythmMidiProcessor::Snapshot& state, bool isFocusedIn) {
        if (index >= state.sequence.trackCount) return;
        focused = isFocusedIn;
        const auto& track = state.sequence.tracks[static_cast<size_t> (index)];
        resolvedEditSlotIdx = sliderseq::resolveEditingPatternIndex (track);
        const auto& pattern = track.patterns[static_cast<size_t> (resolvedEditSlotIdx)];
        const auto& p = mainLnf.currentPalette();

        const int minS = sliderseq::trackMinSlot (track.bottomMode);
        const int maxS = sliderseq::trackMaxSlot (track.activeZones, track.topMode);
        const bool inBot = sliderseq::isTrackInBottomZone (track.slot, track.bottomMode);
        const bool inTop = sliderseq::isTrackInTopZone (track.slot, track.activeZones, track.topMode);
        const bool inGen = ! inBot && ! inTop;
        playingMatchesEditing = inGen && (track.slot - 1 == resolvedEditSlotIdx);

        const bool anySolo = std::any_of (state.sequence.tracks.begin(),
                                          state.sequence.tracks.begin() + state.sequence.trackCount,
                                          [] (const auto& t) { return t.solo; });
        const bool excludedBySolo = anySolo && ! track.solo;
        const bool allThru = (state.playbackMode == sliderseq::PlaybackMode::thru);
        isAudible = ! allThru && sliderseq::isTrackAudible (state.sequence, index, anySolo);

        const bool dimmedVisual = track.muted || excludedBySolo || allThru;
        cachedTrackNum = juce::String (index + 1).paddedLeft ('0', 2);
        titleButton.setTitleParts (cachedTrackNum, juce::String (track.name), dimmedVisual);

        suppressCallbacks = true;
        for (auto* box : { &noteBox, &channelBox, &lenBox, &loopBox, &gateBox, &velScaleBox })
            box->flushDeferredColoursIfIdle();

        slot.getProperties().set ("activeZones", track.activeZones);
        slot.getProperties().set ("topMode", static_cast<int> (track.topMode));
        slot.getProperties().set ("bottomMode", static_cast<int> (track.bottomMode));
        slot.getProperties().set ("dimmedTrack", dimmedVisual);

        const auto& tb = state.bindings[static_cast<size_t> (index)];
        slot.getProperties().set ("midiBound", tb[SliderRhythmMidiProcessor::slot].cc >= 0);
        muteButton.getProperties().set ("midiBound", tb[SliderRhythmMidiProcessor::mute].cc >= 0);
        soloButton.getProperties().set ("midiBound", tb[SliderRhythmMidiProcessor::solo].cc >= 0);
        noteBox.getProperties().set ("midiBound", tb[SliderRhythmMidiProcessor::note].cc >= 0);
        channelBox.getProperties().set ("midiBound", tb[SliderRhythmMidiProcessor::channel].cc >= 0);
        macroDial.getProperties().set ("midiBound", tb[SliderRhythmMidiProcessor::macro].cc >= 0);
        velocityDial.getProperties().set ("midiBound", tb[SliderRhythmMidiProcessor::velocity].cc >= 0);
        modShapeBtn.getProperties().set ("midiBound", tb[SliderRhythmMidiProcessor::modMode].cc >= 0);
        modAmtDial.getProperties().set ("midiBound", tb[SliderRhythmMidiProcessor::modAmount].cc >= 0);
        swingDial.getProperties().set ("midiBound", tb[SliderRhythmMidiProcessor::groove].cc >= 0);
        lenBox.getProperties().set ("midiBound", tb[SliderRhythmMidiProcessor::length].cc >= 0);
        gridBtn.getProperties().set ("midiBound", tb[SliderRhythmMidiProcessor::grid].cc >= 0);
        for (auto& rb : rateButtons)
            rb.getProperties().set ("midiBound", tb[SliderRhythmMidiProcessor::rate].cc >= 0);

        if (! noteBox.isBeingEdited()) noteBox.setValue (track.midiNote, juce::dontSendNotification);
        if (! channelBox.isBeingEdited()) channelBox.setValue (track.midiChannel, juce::dontSendNotification);

        slot.setRange (minS, std::max (minS + 1, maxS), 1);
        slot.setEnabled (maxS > minS);
        slot.setDoubleClickReturnValue (true, static_cast<double> (std::clamp (sliderseq::defaultTrackSlot, 1, track.activeZones)));
        slot.setValue (std::clamp (track.slot, minS, maxS), juce::dontSendNotification);

        macroDial.getProperties().set ("bipolarMid", false);
        macroDial.setDoubleClickReturnValue (true, 0.0);
        macroDial.setValue (track.macroValue, juce::dontSendNotification);

        velocityDial.setValue (track.velocity, juce::dontSendNotification);
        modAmtDial.setValue (track.modAmount, juce::dontSendNotification);
        swingDial.setValue (track.groove, juce::dontSendNotification);
        cachedVelVal = track.velocity;
        cachedModAmtVal = track.modAmount;
        cachedSwgVal = track.groove;
        cachedGlobalSwing = state.sequence.globalSwing;

        lenBox.setRange (1, std::max (2, pattern.grid), 1);
        lenBox.setEnabled (pattern.grid > 1);
        if (! lenBox.isBeingEdited()) lenBox.setValue (pattern.length, juce::dontSendNotification);
        if (! loopBox.isBeingEdited()) loopBox.setValue (track.loopStepsOverride, juce::dontSendNotification);
        if (! gateBox.isBeingEdited()) gateBox.setValue (sliderui::nearestGateIndex (track.gateTicks), juce::dontSendNotification);
        if (! velScaleBox.isBeingEdited())
            velScaleBox.setValue (std::clamp (static_cast<int> (std::lround (pattern.velocityScale * 100.0f)), 10, 200), juce::dontSendNotification);
        suppressCallbacks = false;

        // 4-Corner Fader Routing Buttons
        topRouteBtn.setButtonText ("T:" + juce::String (sliderseq::endZoneShortLabel (track.topMode)));
        const bool topActive = inTop && ! dimmedVisual;
        topRouteBtn.setColour (juce::TextButton::buttonColourId,
                               topActive ? (track.topMode == sliderseq::EndZoneMode::thru ? p.cyanTint : p.orangeTint)
                                         : juce::Colours::transparentBlack);
        topRouteBtn.setColour (juce::TextButton::textColourOffId,
                               track.topMode == sliderseq::EndZoneMode::off ? p.mutedInk
                                   : (track.topMode == sliderseq::EndZoneMode::thru ? p.cyan : p.accentInk));

        botRouteBtn.setButtonText ("0:" + juce::String (sliderseq::endZoneShortLabel (track.bottomMode)));
        const bool botActive = inBot && ! dimmedVisual;
        botRouteBtn.setColour (juce::TextButton::buttonColourId,
                               botActive ? (track.bottomMode == sliderseq::EndZoneMode::thru ? p.cyanTint : p.orangeTint)
                                         : juce::Colours::transparentBlack);
        botRouteBtn.setColour (juce::TextButton::textColourOffId,
                               track.bottomMode == sliderseq::EndZoneMode::off ? p.mutedInk
                                   : (track.bottomMode == sliderseq::EndZoneMode::thru ? p.cyan : p.accentInk));

        const bool slotMapOpen = isSlotMapOpenForTrack && isSlotMapOpenForTrack (index);
        const bool layerThru = (track.midMode == sliderseq::MidRouteMode::genPlusThru);
        midRouteBtn.setButtonText (layerThru ? "SEQ+IN" : "SEQ");
        midRouteBtn.setColour (juce::TextButton::buttonColourId, layerThru ? p.cyanTint : juce::Colours::transparentBlack);
        midRouteBtn.setColour (juce::TextButton::textColourOffId, layerThru ? p.cyan : p.mutedInk);

        // Hero Dot-Matrix Slot Readout (sole clickable Slot Map trigger)
        cachedBadgeKind = 0;
        if (inTop) {
            cachedBadgeKind = (track.topMode == sliderseq::EndZoneMode::thru) ? 2 : 1;
            cachedSlotHero = "T";
            cachedSlotSub = (track.topMode == sliderseq::EndZoneMode::thru) ? "THRU" : "MUTE";
        } else if (inBot) {
            cachedBadgeKind = (track.bottomMode == sliderseq::EndZoneMode::thru) ? 2 : 1;
            cachedSlotHero = "0";
            cachedSlotSub = (track.bottomMode == sliderseq::EndZoneMode::thru) ? "THRU" : "MUTE";
        } else {
            cachedSlotHero = juce::String (track.slot).paddedLeft ('0', 2);
            cachedSlotSub = excludedBySolo ? "EXCL" : (track.muted ? "MUTE" : "SLOT");
        }
        cachedSlotDimmed = dimmedVisual;
        slotDisplayBtn.setDisplayData (cachedSlotHero, cachedSlotSub, cachedBadgeKind, cachedSlotDimmed, slotMapOpen);

        // Pattern bar + explicit-target Undoable Clear
        const juce::String editTag = "S" + juce::String (resolvedEditSlotIdx + 1).paddedLeft ('0', 2);
        const juce::String patPrefix = (! inGen)
            ? (editTag + juce::String::fromUTF8 (" \xc2\xb7 "))
            : (juce::String (resolvedEditSlotIdx + 1).paddedLeft ('0', 2) + " ");
        patternNameBtn.setButtonText (patPrefix + juce::String (pattern.name));
        patternNameBtn.setColour (juce::TextButton::textColourOffId, dimmedVisual ? p.mutedInk : p.ink);

        if (inTop)
            cachedParkedBadge = juce::String ("T:") + sliderseq::endZoneShortLabel (track.topMode)
                              + juce::String::fromUTF8 (" \xc2\xb7 EDIT ") + editTag;
        else if (inBot)
            cachedParkedBadge = juce::String ("0:") + sliderseq::endZoneShortLabel (track.bottomMode)
                              + juce::String::fromUTF8 (" \xc2\xb7 EDIT ") + editTag;
        else
            cachedParkedBadge.clear();

        clearBtn.setButtonText ("CLR " + editTag);
        clearBtn.setColour (juce::TextButton::textColourOffId, p.mutedInk);
        shiftLeftBtn.setColour (juce::TextButton::textColourOffId, p.mutedInk);
        shiftRightBtn.setColour (juce::TextButton::textColourOffId, p.mutedInk);

        // Mod shape short label
        modShapeBtn.setButtonText (compactModShapeLabel (track.modShape));
        modShapeBtn.setColour (juce::TextButton::textColourOffId, p.ink);

        // 2x3 controls
        gridBtn.setButtonText (juce::String (pattern.grid));
        gridBtn.setColour (juce::TextButton::textColourOffId, p.ink);
        const auto chokeText = sliderui::formatChokeLabel (track.chokeMask, state.sequence.trackCount);
        chokeBtn.setButtonText (chokeText);
        chokeBtn.setColour (juce::TextButton::textColourOffId, chokeText == "OFF" ? p.mutedInk : p.accentInk);
        velScaleBox.applyThemeColourSafe (juce::Slider::textBoxTextColourId,
                                          std::abs (pattern.velocityScale - 1.0f) > 0.01f ? p.accentInk : p.ink);
        loopBox.applyThemeColourSafe (juce::Slider::textBoxTextColourId,
                                      track.loopStepsOverride > 0 ? p.cyan : p.ink);

        for (int i = 0; i < 5; ++i) {
            const bool activeRate = std::abs (track.rate - sliderui::kRates[static_cast<size_t> (i)]) < 1e-6;
            auto& rb = rateButtons[static_cast<size_t> (i)];
            rb.getProperties().set ("segmentActive", activeRate);
            rb.setColour (juce::TextButton::textColourOffId, activeRate ? p.ink : p.mutedInk);
            rb.repaint();
        }

        muteButton.setColour (juce::TextButton::buttonColourId, track.muted ? p.muteRed : juce::Colours::transparentBlack);
        muteButton.setColour (juce::TextButton::textColourOffId, track.muted ? p.onAccent : p.mutedInk);
        soloButton.setColour (juce::TextButton::buttonColourId, track.solo ? p.soloCyan : juce::Colours::transparentBlack);
        soloButton.setColour (juce::TextButton::textColourOffId, track.solo ? p.onAccent : p.mutedInk);

        cachedTrack = track;
        cachedVelScale = pattern.velocityScale;
        cachedEffTrack = sliderseq::computeEffectiveTrackForPattern (track, pattern);
        cachedEffSlot = sliderseq::resolveEffectiveTrackSlot (track);
        refreshMacroButtonVisual (track);
        cachedMacroStatus = sliderui::formatMacroStatus (track, pattern, cachedMacroColourKind);

        const int nowStep = (isAudible && playingMatchesEditing) ? processor.getActiveStep (index) : -1;
        stepGrid.setPatternData (track, resolvedEditSlotIdx, nowStep, isAudible, p, mainLnf.getUiScale(), cachedParkedBadge);
        repaint();
    }

    void paint (juce::Graphics& g) override {
        const auto& p = mainLnf.currentPalette();
        const int w = getWidth();
        const int h = getHeight();
        const auto micro = mainLnf.fontMicro();

        g.fillAll (p.chassis);
        g.setColour (p.panelWell);
        g.fillRect (0, 0, w - 1, headerBandBottomY);
        if (focused) {
            g.setColour (p.orange);
            g.fillRect (0, 0, w - 1, 2);
        }

        // Hairline section dividers
        g.setColour (p.hairline);
        g.drawVerticalLine (w - 1, 0.0f, static_cast<float> (h));
        g.drawHorizontalLine (headerBandBottomY, 0.0f, static_cast<float> (w - 1));
        g.drawHorizontalLine (macroBandBottomY, 6.0f, static_cast<float> (w - 7));
        g.drawHorizontalLine (rateRowY - 3, 6.0f, static_cast<float> (w - 7));
        g.drawHorizontalLine (soundRowY - 3, 6.0f, static_cast<float> (w - 7));
        g.drawHorizontalLine (patRowY - 3, 6.0f, static_cast<float> (w - 7));
        g.drawHorizontalLine (paramRowAY - 2, 6.0f, static_cast<float> (w - 7));
        g.drawHorizontalLine (paramRowBY - 1, 6.0f, static_cast<float> (w - 7));

        // NOTE / CH micro silkscreen labels
        g.setFont (micro);
        g.setColour (p.mutedInk);
        g.drawText ("NOTE", 6, noteRowY, 32, noteRowH, juce::Justification::centredLeft, false);
        g.drawText ("CH", chLabelX, noteRowY, 18, noteRowH, juce::Justification::centredLeft, false);

        // Macro labels & live readout (positioned directly below NOTE/CH and above Hero Fader)
        g.setFont (micro);
        g.setColour (p.mutedInk);
        g.drawText ("MACRO", 4, macroRowY, 44, 11, juce::Justification::centred, false);
        g.setFont (compactLayout ? micro : mainLnf.fontControl());
        const auto mCol = cachedMacroColourKind == 1 ? p.accentInk
                        : cachedMacroColourKind == 2 ? p.cyan : p.mutedInk;
        g.setColour (mCol);
        g.drawFittedText (cachedMacroStatus, macroDragBadge.getX(), editMacroBtn.getBottom() + 1,
                          std::max (40, w - macroDragBadge.getX() - 6), compactLayout ? 14 : 16,
                          juce::Justification::centredLeft, 1, 0.82f);

        // 1-Row Sound Shaping labels & live values (VEL / MOD / DEPTH / SWG)
        g.setFont (micro);
        g.setColour (p.mutedInk);
        g.drawText ("VEL", velocityDial.getX() - 8, soundRowY, velocityDial.getWidth() + 16, 11, juce::Justification::centred, false);
        g.drawText ("MOD", modShapeBtn.getX(), soundRowY, modShapeBtn.getWidth(), 11, juce::Justification::centred, false);
        g.drawText ("DEPTH", modAmtDial.getX() - 10, soundRowY, modAmtDial.getWidth() + 20, 11, juce::Justification::centred, false);
        g.drawText ("SWG", swingDial.getX() - 8, soundRowY, swingDial.getWidth() + 16, 11, juce::Justification::centred, false);

        g.setColour (p.ink);
        g.drawText (juce::String (cachedVelVal), velocityDial.getX() - 8, velocityDial.getBottom(),
                    velocityDial.getWidth() + 16, 12, juce::Justification::centred, false);
        g.setColour (cachedModAmtVal == 0 ? p.mutedInk : p.ink);
        g.drawText (juce::String (cachedModAmtVal), modAmtDial.getX() - 8, modAmtDial.getBottom(),
                    modAmtDial.getWidth() + 16, 12, juce::Justification::centred, false);
        g.setColour (cachedSwgVal == 0 ? p.mutedInk
                   : (cachedGlobalSwing > 0 ? p.cyan
                    : (cachedGlobalSwing < 0 ? p.accentInk : p.ink)));
        g.drawText (juce::String (cachedSwgVal) + "%", swingDial.getX() - 10, swingDial.getBottom(),
                    swingDial.getWidth() + 20, 12, juce::Justification::centred, false);

        // 2x3 Parameter Micro Labels (LEN / GRID / LOOP & GATE / CHOKE / VEL %)
        const int colW = (w - 1) / 3;
        const int col2W = (w - 1) - colW * 2;
        g.setColour (p.hairline);
        g.drawVerticalLine (colW, static_cast<float> (paramRowAY), static_cast<float> (stepGrid.getY() - 2));
        g.drawVerticalLine (colW * 2, static_cast<float> (paramRowAY), static_cast<float> (stepGrid.getY() - 2));

        g.setFont (micro);
        g.setColour (p.mutedInk);
        g.drawText ("LEN", 1, paramRowAY + 1, colW - 2, 11, juce::Justification::centred, false);
        g.drawText ("GRID", colW + 1, paramRowAY + 1, colW - 2, 11, juce::Justification::centred, false);
        g.drawText ("LOOP", colW * 2 + 1, paramRowAY + 1, col2W - 1, 11, juce::Justification::centred, false);
        g.drawText ("GATE", 1, paramRowBY + 1, colW - 2, 11, juce::Justification::centred, false);
        g.drawText ("CHOKE", colW + 1, paramRowBY + 1, colW - 2, 11, juce::Justification::centred, false);
        g.drawText ("VEL %", colW * 2 + 1, paramRowBY + 1, col2W - 1, 11, juce::Justification::centred, false);
    }

    void paintOverChildren (juce::Graphics& g) override {
        const auto& p = mainLnf.currentPalette();
        const int zCount = std::clamp (cachedTrack.macroZoneCount, 1, sliderseq::maxMacroZones);

        // Find whether a target is bound by any Macro zone, its first accent colour, and its final target value.
        auto findTargetInfo = [&] (sliderseq::MacroTarget tgt, juce::Colour& outCol, int& outDest, double& outMaxProg) -> bool {
            bool found = false;
            outMaxProg = 0.0;
            for (int i = 0; i < zCount; ++i) {
                const auto& z = cachedTrack.macroZones[static_cast<size_t> (i)];
                if (z.target != tgt) continue;
                if (! found) {
                    outCol = sliderui::macroZoneAccentColour (i, p);
                    found = true;
                }
                outDest = z.targetValue;
                outMaxProg = std::max (outMaxProg, sliderseq::evaluateMacroZoneProgress (z, cachedTrack.macroValue));
            }
            return found;
        };

        // 1. Live modulation arcs on bound rotary knobs (VEL / AMT / SWG)
        auto drawKnobModArc = [&] (const sliderui::ControlSlider& dial, sliderseq::MacroTarget tgt,
                                   double minV, double maxV, double baseVal, double effVal) {
            juce::Colour col;
            int destVal = 0;
            double maxProg = 0.0;
            if (! findTargetInfo (tgt, col, destVal, maxProg)) return;
            const auto b = dial.getBounds().toFloat();
            if (b.isEmpty()) return;
            const auto rp = dial.getRotaryParameters();
            const float size = std::min (b.getWidth(), b.getHeight());
            const float arcR = size * 0.5f - 2.0f;
            if (arcR <= 2.0f) return;
            const auto norm = [minV, maxV] (double v) {
                return static_cast<float> (std::clamp ((v - minV) / std::max (1e-6, maxV - minV), 0.0, 1.0));
            };
            const float aBase = juce::jmap (norm (baseVal), rp.startAngleRadians, rp.endAngleRadians);
            const float aDest = juce::jmap (norm (static_cast<double> (destVal)), rp.startAngleRadians, rp.endAngleRadians);
            const float aEff = juce::jmap (norm (effVal), rp.startAngleRadians, rp.endAngleRadians);
            const auto c = b.getCentre();

            if (std::abs (aDest - aBase) > 0.02f) {
                juce::Path spanArc;
                spanArc.addCentredArc (c.x, c.y, arcR, arcR, 0.0f,
                                       std::min (aBase, aDest), std::max (aBase, aDest), true);
                g.setColour (col.withAlpha (0.36f));
                g.strokePath (spanArc, juce::PathStrokeType (1.8f, juce::PathStrokeType::curved, juce::PathStrokeType::rounded));
            }
            if (std::abs (aEff - aBase) > 0.02f) {
                juce::Path liveArc;
                liveArc.addCentredArc (c.x, c.y, arcR, arcR, 0.0f,
                                       std::min (aBase, aEff), std::max (aBase, aEff), true);
                g.setColour (col.withAlpha (0.95f));
                g.strokePath (liveArc, juce::PathStrokeType (2.4f, juce::PathStrokeType::curved, juce::PathStrokeType::rounded));
                const juce::Point<float> tip (c.x + std::sin (aEff) * arcR, c.y - std::cos (aEff) * arcR);
                g.fillEllipse (tip.x - 2.2f, tip.y - 2.2f, 4.4f, 4.4f);
            } else {
                const juce::Point<float> dot (c.x + std::sin (aDest) * arcR, c.y - std::cos (aDest) * arcR);
                g.setColour (col.withAlpha (0.75f));
                g.fillEllipse (dot.x - 1.8f, dot.y - 1.8f, 3.6f, 3.6f);
            }
        };

        drawKnobModArc (velocityDial, sliderseq::MacroTarget::velocity, 1.0, 127.0,
                        static_cast<double> (cachedTrack.velocity), static_cast<double> (cachedEffTrack.velocity));
        drawKnobModArc (modAmtDial, sliderseq::MacroTarget::modAmount, 0.0, 100.0,
                        static_cast<double> (cachedTrack.modAmount), static_cast<double> (cachedEffTrack.modAmount));
        drawKnobModArc (swingDial, sliderseq::MacroTarget::swing, 0.0, 100.0,
                        static_cast<double> (cachedTrack.groove), static_cast<double> (cachedEffTrack.groove));

        // 2. Crisp accent indicator bars on bound box / segment / fader controls
        auto drawBoxModBar = [&] (const juce::Rectangle<int>& rect, sliderseq::MacroTarget tgt) {
            juce::Colour col;
            int destVal = 0;
            double maxProg = 0.0;
            if (! findTargetInfo (tgt, col, destVal, maxProg)) return;
            const auto bf = rect.toFloat();
            g.setColour (col.withAlpha (0.30f));
            g.fillRect (bf.getX() + 3.0f, bf.getBottom() - 2.0f, std::max (4.0f, bf.getWidth() - 6.0f), 2.0f);
            if (maxProg > 0.0) {
                g.setColour (col.withAlpha (0.92f));
                g.fillRect (bf.getX() + 3.0f, bf.getBottom() - 2.0f,
                            std::max (3.0f, (bf.getWidth() - 6.0f) * static_cast<float> (maxProg)), 2.0f);
            }
        };
        drawBoxModBar (loopBox.getBounds(), sliderseq::MacroTarget::loopSteps);
        drawBoxModBar (gateBox.getBounds(), sliderseq::MacroTarget::gate);
        drawBoxModBar (velScaleBox.getBounds(), sliderseq::MacroTarget::velScale);
        {
            juce::Colour col;
            int destVal = 0;
            double maxProg = 0.0;
            if (findTargetInfo (sliderseq::MacroTarget::rate, col, destVal, maxProg)) {
                const auto rateRect = rateButtons[0].getBounds().getUnion (rateButtons[4].getBounds());
                drawBoxModBar (rateRect, sliderseq::MacroTarget::rate);
                if (std::abs (cachedEffTrack.rate - cachedTrack.rate) > 1e-6) {
                    for (int i = 0; i < 5; ++i) {
                        if (std::abs (cachedEffTrack.rate - sliderui::kRates[static_cast<size_t> (i)]) < 1e-6) {
                            g.setColour (col);
                            g.drawRoundedRectangle (rateButtons[static_cast<size_t> (i)].getBounds().toFloat().reduced (0.5f), 1.5f, 1.4f);
                            break;
                        }
                    }
                }
            }
        }
        {
            juce::Colour col;
            int destVal = 0;
            double maxProg = 0.0;
            if (findTargetInfo (sliderseq::MacroTarget::slot, col, destVal, maxProg)) {
                const auto sb = slot.getBounds().toFloat();
                const int minS = sliderseq::trackMinSlot (cachedTrack.bottomMode);
                const int maxS = sliderseq::trackMaxSlot (cachedTrack.activeZones, cachedTrack.topMode);
                if (maxS > minS) {
                    const float norm = static_cast<float> (std::clamp (cachedEffSlot, minS, maxS) - minS)
                                     / static_cast<float> (maxS - minS);
                    const float yMark = sb.getBottom() - 10.0f - norm * std::max (8.0f, sb.getHeight() - 20.0f);
                    g.setColour (col.withAlpha (maxProg > 0.0 ? 0.95f : 0.45f));
                    g.fillRoundedRectangle (sb.getX() + 4.0f, yMark - 1.5f, sb.getWidth() - 8.0f, 3.0f, 1.0f);
                }
            }
        }

        // 3. Drag-to-bind drop target outlines & active hover highlight
        if (macroDragActive) {
            static constexpr std::array<sliderseq::MacroTarget, 8> kDropTargets {{
                sliderseq::MacroTarget::slot,
                sliderseq::MacroTarget::rate,
                sliderseq::MacroTarget::velocity,
                sliderseq::MacroTarget::modAmount,
                sliderseq::MacroTarget::swing,
                sliderseq::MacroTarget::loopSteps,
                sliderseq::MacroTarget::gate,
                sliderseq::MacroTarget::velScale
            }};
            for (const auto tgt : kDropTargets) {
                const auto r = dropHighlightBoundsForTarget (tgt).toFloat().reduced (0.5f);
                if (r.isEmpty()) continue;
                const bool isHovered = hoveredDropTarget.has_value() && *hoveredDropTarget == tgt;
                if (isHovered) {
                    g.setColour (p.orange.withAlpha (0.20f));
                    g.fillRoundedRectangle (r, 3.0f);
                    g.setColour (p.orange);
                    g.drawRoundedRectangle (r, 3.0f, 1.8f);

                    const juce::String tag = macroDragZoneIdx >= 0
                        ? ("BIND Z" + juce::String (macroDragZoneIdx + 1) + " -> " + sliderseq::macroTargetShortLabel (tgt))
                        : (juce::String ("BIND -> ") + sliderseq::macroTargetShortLabel (tgt));
                    const auto pillW = std::min (getWidth() - 8, 92);
                    const int pillX = std::clamp (static_cast<int> (r.getCentreX()) - pillW / 2, 4, std::max (4, getWidth() - pillW - 4));
                    const int pillY = std::max (4, static_cast<int> (r.getY()) - 18);
                    const juce::Rectangle<int> pill (pillX, pillY, pillW, 16);
                    g.setColour (p.orange);
                    g.fillRoundedRectangle (pill.toFloat(), 2.0f);
                    g.setFont (mainLnf.fontMicro());
                    g.setColour (p.onAccent);
                    g.drawFittedText (tag, pill.reduced (3, 0), juce::Justification::centred, 1, 0.85f);
                } else {
                    g.setColour (p.orange.withAlpha (0.42f));
                    g.drawRoundedRectangle (r, 2.5f, 1.0f);
                }
            }
        }
    }

    void resized() override {
        const int w = getWidth();
        const int h = getHeight();
        const int usable = std::max (80, w - 12);
        compactLayout = (h < kCompactStripThresholdH);

        // 1. Track Title + M / S
        const int titleH = compactLayout ? 20 : 22;
        const int msW = compactLayout ? 26 : 30;
        titleButton.setBounds (4, compactLayout ? 2 : 4, std::max (60, w - msW * 2 - 14), titleH);
        muteButton.setBounds (w - msW * 2 - 7, compactLayout ? 2 : 4, msW, titleH);
        soloButton.setBounds (w - msW - 4, compactLayout ? 2 : 4, msW, titleH);

        // 2. NOTE (click -> picker, drag -> sweep, right-click -> type) + CH (click -> menu, drag -> sweep)
        noteRowY = titleButton.getBottom() + (compactLayout ? 1 : 2);
        noteRowH = compactLayout ? 18 : 20;
        const int chBoxW = compactLayout ? 28 : 32;
        const int chBoxX = w - chBoxW - 6;
        chLabelX = chBoxX - 18;
        const int noteX = 38;
        noteBox.setBounds (noteX, noteRowY, std::max (54, chLabelX - noteX - 6), noteRowH);
        channelBox.setBounds (chBoxX, noteRowY, chBoxW, noteRowH);
        headerBandBottomY = noteRowY + noteRowH + (compactLayout ? 2 : 3);

        // Uniform fixed grid height across all strips keeps every horizontal control band razor-aligned
        // across tracks whether a track uses 12, 16, 32, 48, or 64 steps!
        const int desiredGridH = compactLayout ? 68 : 100;
        const int paramRowH = compactLayout ? 24 : 28;
        const int patH = compactLayout ? 20 : 22;
        const int soundH = compactLayout ? 46 : 56;
        const int macroH = compactLayout ? 36 : 45;
        const int rateH = compactLayout ? 19 : 22;
        const int secGap = compactLayout ? 4 : 6;

        // 3. Compact Macro Strip directly below NOTE/CH and ABOVE Hero 3-Zone Fader
        macroRowY = headerBandBottomY + (compactLayout ? 3 : 4);
        const int macroDialSz = compactLayout ? 23 : 30;
        const int macroBtnH = compactLayout ? 18 : 21;
        const int badgeW = compactLayout ? 19 : 22;
        macroDial.setBounds (6 + (40 - macroDialSz) / 2, macroRowY + 12, macroDialSz, macroDialSz);
        macroDragBadge.setBounds (50, macroRowY + 2, badgeW, macroBtnH);
        const int editX = macroDragBadge.getRight() + 4;
        editMacroBtn.setBounds (editX, macroRowY + 2, std::max (48, w - editX - 6), macroBtnH);
        macroBandBottomY = macroRowY + macroH + (compactLayout ? 2 : 3);

        const int gridY = std::max (macroBandBottomY + 100, h - desiredGridH - 4);
        const int gridH = std::max (48, h - gridY - 4);
        stepGrid.setBounds (5, gridY, w - 10, gridH);

        paramRowBY = gridY - paramRowH - 2;
        paramRowAY = paramRowBY - paramRowH - 1;
        patRowY = paramRowAY - patH - secGap;
        soundRowY = patRowY - soundH - secGap;
        rateRowY = soundRowY - rateH - secGap;

        // 4. Hero 3-Zone Fader Bay + Corner Routing + Clickable Dot-Matrix Slot Display (sole Slot Map trigger)
        const int faderTop = macroBandBottomY + 3;
        const int faderBot = rateRowY - secGap;
        const int faderH = std::max (84, faderBot - faderTop);
        const int slotW = 66;
        // Center fader rail strictly at strip width / 2! (railX = 0.625 * 66 = 41.25 -> slotX = w/2 - 41)
        const int slotX = std::max (40, (w / 2) - 41);
        slot.setBounds (slotX, faderTop, slotW, faderH);

        const int cornerH = compactLayout ? 17 : 19;
        const int leftCornerW = std::clamp (slotX - 6, 44, 62);
        const int rightCornerW = std::clamp (w - slot.getRight() - 8, 48, 66);
        topRouteBtn.setBounds (4, faderTop + 1, leftCornerW, cornerH);
        botRouteBtn.setBounds (4, faderTop + faderH - cornerH - 1, leftCornerW, cornerH);
        midRouteBtn.setBounds (w - rightCornerW - 6, faderTop + faderH - cornerH - 1, rightCornerW, cornerH);

        const int dispW = compactLayout ? std::min (64, std::max (50, w - slot.getRight() - 6))
                                        : std::min (78, std::max (62, w - slot.getRight() - 8));
        const int dispMaxH = std::max (40, faderH - cornerH - 8);
        const int dispH = std::min (dispMaxH, compactLayout ? 56 : 74);
        const int dispX = w - dispW - 6;
        const int dispY = faderTop + 2 + std::max (0, (dispMaxH - dispH) / 2);
        slotDisplayBtn.setBounds (dispX, dispY, dispW, dispH);

        // 5. 5-Segment Rate Bar
        const int rateGap = 2;
        const int rateW = (usable - 4 * rateGap) / 5;
        for (int i = 0; i < 5; ++i)
            rateButtons[static_cast<size_t> (i)].setBounds (6 + i * (rateW + rateGap), rateRowY, rateW, rateH);

        // 6. 1-Row Sound Shaping (VEL / MOD / AMT / SWG%)
        const int knobSz = compactLayout ? 22 : 28;
        const int modW = std::clamp (usable * 32 / 100, 58, 86);
        const int sideSpan = (usable - modW) / 3;
        const int kY = soundRowY + 11;
        velocityDial.setBounds (6 + (sideSpan - knobSz) / 2, kY, knobSz, knobSz);
        modShapeBtn.setBounds (6 + sideSpan + 2, kY + (knobSz - (compactLayout ? 18 : 22)) / 2, modW - 4, compactLayout ? 18 : 22);
        modAmtDial.setBounds (6 + sideSpan + modW + (sideSpan - knobSz) / 2, kY, knobSz, knobSz);
        swingDial.setBounds (6 + sideSpan * 2 + modW + (sideSpan - knobSz) / 2, kY, knobSz, knobSz);

        // 7. Pattern Bar + < > + CLR Sxx
        const int clrW = compactLayout ? 44 : 50;
        const int shW = compactLayout ? 18 : 20;
        const int patW = std::max (58, usable - clrW - shW * 2 - 6);
        patternNameBtn.setBounds (6, patRowY, patW, patH);
        shiftLeftBtn.setBounds (patternNameBtn.getRight() + 2, patRowY, shW, patH);
        shiftRightBtn.setBounds (shiftLeftBtn.getRight() + 2, patRowY, shW, patH);
        clearBtn.setBounds (shiftRightBtn.getRight() + 2, patRowY, clrW, patH);

        // 8. 2x3 Timing & Fine Controls (LEN / GRID / LOOP & GATE / CHOK / VSCL)
        const int colW = (w - 1) / 3;
        const int col2W = (w - 1) - colW * 2;
        const int valH = compactLayout ? 14 : 17;
        lenBox.setBounds (2, paramRowAY + 11, colW - 4, valH);
        gridBtn.setBounds (colW + 2, paramRowAY + 11, colW - 4, valH);
        loopBox.setBounds (colW * 2 + 2, paramRowAY + 11, col2W - 3, valH);

        gateBox.setBounds (2, paramRowBY + 11, colW - 4, valH);
        chokeBtn.setBounds (colW + 2, paramRowBY + 11, colW - 4, valH);
        velScaleBox.setBounds (colW * 2 + 2, paramRowBY + 11, col2W - 3, valH);
    }

    void mouseDown (const juce::MouseEvent&) override {
        if (onCancelLearn) onCancelLearn();
        if (onSelectTrack) onSelectTrack (index);
    }

private:
    static juce::String compactModShapeLabel (sliderseq::ModShape shape) {
        switch (shape) {
            case sliderseq::ModShape::rampUp:   return "RAMP+";
            case sliderseq::ModShape::rampDown: return "RAMP-";
            case sliderseq::ModShape::cos8:     return "COS 8";
            case sliderseq::ModShape::cos16:    return "COS 16";
            case sliderseq::ModShape::random:   return "RAND";
            case sliderseq::ModShape::count:    break;
        }
        return "RAMP+";
    }

    bool handleNonLearnable (const juce::String& name) {
        if (isPickingLearn && isPickingLearn()) {
            if (onTransientNotice) onTransientNotice (name + " CANNOT BE MIDI LEARNED");
            return true;
        }
        if (onCancelLearn) onCancelLearn();
        return false;
    }

    bool intercept (SliderRhythmMidiProcessor::Control control) {
        return onControlLearn && onControlLearn (index, control);
    }

    juce::Component* dialogParent() {
        return onRequestDialogParent ? onRequestDialogParent() : static_cast<juce::Component*> (this);
    }

    void refreshMacroButtonVisual (const sliderseq::Track& track) {
        const auto& p = mainLnf.currentPalette();
        const int zCount = std::clamp (track.macroZoneCount, 1, sliderseq::maxMacroZones);
        int boundCount = 0;
        for (int i = 0; i < zCount; ++i)
            if (track.macroZones[static_cast<size_t> (i)].target != sliderseq::MacroTarget::none)
                ++boundCount;
        const bool isOpen = isMacroEditorOpenForTrack && isMacroEditorOpenForTrack (index);
        const bool narrowBtn = editMacroBtn.getWidth() > 0 && editMacroBtn.getWidth() < 122;
        juce::String label = "EDIT MACRO";
        if (boundCount > 0)
            label = (narrowBtn ? "EDIT " : "EDIT MACRO ") + juce::String::fromUTF8 ("\xc2\xb7 ") + juce::String (boundCount) + "Z";
        editMacroBtn.setButtonText (label);
        editMacroBtn.setColour (juce::TextButton::buttonColourId, isOpen ? p.orangeTint : juce::Colours::transparentBlack);
        editMacroBtn.setColour (juce::TextButton::textColourOffId, isOpen ? p.accentInk : p.ink);
        const juce::Colour ledCol = isOpen ? p.orange
                                  : (boundCount > 0 && track.macroValue > 0 ? p.orange
                                   : (boundCount > 0 ? p.cyan : juce::Colours::transparentBlack));
        editMacroBtn.getProperties().set ("statusLed", static_cast<int64_t> (ledCol.isTransparent() ? 0 : ledCol.getARGB()));
    }

    juce::Rectangle<int> dropHighlightBoundsForTarget (sliderseq::MacroTarget tgt) const noexcept {
        switch (tgt) {
            case sliderseq::MacroTarget::slot:
                return slot.getBounds().expanded (2, 1);
            case sliderseq::MacroTarget::rate:
                return rateButtons[0].getBounds().getUnion (rateButtons[4].getBounds()).expanded (2, 2);
            case sliderseq::MacroTarget::velocity:
                return { velocityDial.getX() - 8, soundRowY, velocityDial.getWidth() + 16, std::max (36, patRowY - soundRowY - 3) };
            case sliderseq::MacroTarget::modAmount:
                return { modAmtDial.getX() - 8, soundRowY, modAmtDial.getWidth() + 16, std::max (36, patRowY - soundRowY - 3) };
            case sliderseq::MacroTarget::swing:
                return { swingDial.getX() - 8, soundRowY, swingDial.getWidth() + 16, std::max (36, patRowY - soundRowY - 3) };
            case sliderseq::MacroTarget::loopSteps:
                return loopBox.getBounds().withTop (paramRowAY + 1).expanded (1, 1);
            case sliderseq::MacroTarget::gate:
                return gateBox.getBounds().withTop (paramRowBY + 1).expanded (1, 1);
            case sliderseq::MacroTarget::velScale:
                return velScaleBox.getBounds().withTop (paramRowBY + 1).expanded (1, 1);
            case sliderseq::MacroTarget::none:
            case sliderseq::MacroTarget::densityUp:
            case sliderseq::MacroTarget::densityDn:
            case sliderseq::MacroTarget::humanize:
            case sliderseq::MacroTarget::tighten:
            case sliderseq::MacroTarget::count:
                break;
        }
        return {};
    }

    std::optional<sliderseq::MacroTarget> macroTargetAtPoint (juce::Point<int> pt) const noexcept {
        static constexpr std::array<sliderseq::MacroTarget, 8> kOrder {{
            sliderseq::MacroTarget::velocity,
            sliderseq::MacroTarget::modAmount,
            sliderseq::MacroTarget::swing,
            sliderseq::MacroTarget::loopSteps,
            sliderseq::MacroTarget::gate,
            sliderseq::MacroTarget::velScale,
            sliderseq::MacroTarget::rate,
            sliderseq::MacroTarget::slot
        }};
        for (const auto tgt : kOrder)
            if (dropHighlightBoundsForTarget (tgt).contains (pt))
                return tgt;
        return std::nullopt;
    }

    void bindMacroTargetFromDrop (int srcZone, sliderseq::MacroTarget tgt) {
        const auto snap = processor.snapshot();
        if (index >= snap->sequence.trackCount) return;
        const auto& track = snap->sequence.tracks[static_cast<size_t> (index)];
        const int editSlot = sliderseq::resolveEditingPatternIndex (track);
        const float velScale = track.patterns[static_cast<size_t> (editSlot)].velocityScale;

        auto zones = track.macroZones;
        int count = std::clamp (track.macroZoneCount, 1, sliderseq::maxMacroZones);
        int destZone = -1;
        if (srcZone >= 0 && srcZone < count) {
            destZone = srcZone;
        } else {
            for (int i = 0; i < count; ++i) {
                if (zones[static_cast<size_t> (i)].target == sliderseq::MacroTarget::none) {
                    destZone = i;
                    break;
                }
            }
            if (destZone < 0 && count < sliderseq::maxMacroZones) {
                destZone = count;
                zones[static_cast<size_t> (destZone)] = { 0, 100, tgt, 0 };
                ++count;
            } else if (destZone < 0) {
                destZone = count - 1;
            }
        }

        auto& z = zones[static_cast<size_t> (destZone)];
        z.target = tgt;
        z.targetValue = sliderseq::defaultMacroTargetValueForTrack (tgt, track, velScale);
        processor.setTrackMacroZones (index, zones, count,
                                      "Bind T" + std::to_string (index + 1) + " Macro Z" + std::to_string (destZone + 1)
                                          + " -> " + sliderseq::macroTargetShortLabel (tgt));
        if (onTransientNotice)
            onTransientNotice ("T" + juce::String (index + 1) + " MACRO Z" + juce::String (destZone + 1)
                               + " -> " + juce::String (sliderseq::macroTargetShortLabel (tgt)));
        if (onMacroZonesUpdated) onMacroZonesUpdated();
        if (onTracksModified) onTracksModified();
    }

    void clearCurrentSlotUndoable (int pinnedSlot = -1) {
        if (handleNonLearnable ("CLR")) return;
        if (onSelectTrack) onSelectTrack (index);
        const int t = index;
        const int s = (pinnedSlot >= 0) ? pinnedSlot : resolvedEditSlotIdx;
        processor.editUndoable ("Clear T" + std::to_string (t + 1) + " Slot " + std::to_string (s + 1),
                                SliderRhythmMidiProcessor::UndoScope::patternSlot, t, s,
                                [t, s] (auto& snap) {
            auto& pat = snap.sequence.tracks[static_cast<size_t> (t)].patterns[static_cast<size_t> (s)];
            pat.steps.fill (false);
            pat.name = "Empty";
        });
        if (onTracksModified) onTracksModified();
    }

    void rotateActivePattern (int dir, int pinnedSlot = -1) {
        if (handleNonLearnable ("Shift")) return;
        if (onSelectTrack) onSelectTrack (index);
        const int t = index;
        const int s = (pinnedSlot >= 0) ? pinnedSlot : resolvedEditSlotIdx;
        processor.editUndoable (dir < 0 ? "Shift Steps Left" : "Shift Steps Right",
                                SliderRhythmMidiProcessor::UndoScope::patternSlot, t, s,
                                [t, s, dir] (auto& snap) {
            auto& pat = snap.sequence.tracks[static_cast<size_t> (t)].patterns[static_cast<size_t> (s)];
            const int len = std::clamp (pat.length, 1, std::clamp (pat.grid, 1, 64));
            if (len <= 1) return;
            std::array<bool, 64> rotated = pat.steps;
            for (int i = 0; i < len; ++i) {
                const int src = (i - dir + len) % len;
                rotated[static_cast<size_t> (i)] = pat.steps[static_cast<size_t> (src)];
            }
            pat.steps = rotated;
        });
        if (onTracksModified) onTracksModified();
    }

    void showStepQuickMenu() {
        const auto clip = onGetClipboard ? onGetClipboard() : std::nullopt;
        const int s = resolvedEditSlotIdx;
        const juce::String sTag = "S" + juce::String (s + 1).paddedLeft ('0', 2);
        juce::PopupMenu menu;
        menu.addSectionHeader ("Slot " + sTag + " Clipboard");
        menu.addItem (3, "Copy " + sTag);
        menu.addItem (4, "Paste Into " + sTag, clip.has_value());
        menu.setLookAndFeel (&mainLnf);
        juce::Component::SafePointer<TrackStrip> safe (this);
        menu.showMenuAsync (juce::PopupMenu::Options().withTargetComponent (&stepGrid),
                            [safe, s, clip] (int res) {
            if (safe == nullptr || res == 0) return;
            if (res == 3) {
                const auto snap = safe->processor.snapshot();
                if (safe->onCopyPattern)
                    safe->onCopyPattern (snap->sequence.tracks[static_cast<size_t> (safe->index)].patterns[static_cast<size_t> (s)]);
            } else if (res == 4 && clip.has_value()) {
                const int t = safe->index;
                safe->processor.editUndoable ("Paste Slot " + std::to_string (s + 1),
                                              SliderRhythmMidiProcessor::UndoScope::patternSlot, t, s,
                                              [t, s, beat = *clip] (auto& st) {
                    st.sequence.tracks[static_cast<size_t> (t)].patterns[static_cast<size_t> (s)] = beat;
                });
                if (safe->onTracksModified) safe->onTracksModified();
            }
        });
    }

    void showChannelMenu() {
        const int curCh = std::clamp (static_cast<int> (std::lround (channelBox.getValue())), 1, 16);
        juce::PopupMenu menu;
        menu.addSectionHeader ("Track T" + juce::String (index + 1).paddedLeft ('0', 2) + " MIDI Channel");
        for (int ch = 1; ch <= 16; ++ch) {
            const juce::String lbl = (ch == 10) ? "Channel 10 (GM Drums)" : ("Channel " + juce::String (ch));
            menu.addItem (100 + ch, lbl, true, curCh == ch);
        }
        menu.addSeparator();
        menu.addSectionHeader ("Batch Apply");
        menu.addItem (1, "Apply Channel " + juce::String (curCh) + " to All Tracks");
        if (curCh != 10)
            menu.addItem (2, "Set All Tracks to Channel 10 (GM Drums)");
        if (curCh != 1)
            menu.addItem (3, "Set All Tracks to Channel 1");
        menu.setLookAndFeel (&mainLnf);
        juce::Component::SafePointer<TrackStrip> safe (this);
        menu.showMenuAsync (juce::PopupMenu::Options().withTargetComponent (&channelBox),
                            [safe, curCh] (int res) {
            if (safe == nullptr || res == 0) return;
            if (res >= 101 && res <= 116) {
                SliderRhythmMidiProcessor::StateOp op;
                op.kind = SliderRhythmMidiProcessor::OpKind::setMidiChannel;
                op.track = safe->index;
                op.arg0 = res - 100;
                safe->processor.applyUiOp (op);
                if (safe->onTracksModified) safe->onTracksModified();
                return;
            }
            const int ch = res == 1 ? curCh : (res == 2 ? 10 : 1);
            safe->processor.editUndoable ("Set All Tracks CH " + std::to_string (ch),
                                          SliderRhythmMidiProcessor::UndoScope::allTracksAndMapping, 0, 0,
                                          [ch] (auto& s) {
                for (auto& tr : s.sequence.tracks) tr.midiChannel = ch;
            });
            if (safe->onTracksModified) safe->onTracksModified();
        });
    }

    void showTopModeMenu() {
        const auto snap = processor.snapshot();
        const auto cur = snap->sequence.tracks[static_cast<size_t> (index)].topMode;
        juce::PopupMenu m;
        m.addSectionHeader ("Top End-Zone (Above Active Slots)");
        m.addItem (1, "T: THRU (Pass Live MIDI)", true, cur == sliderseq::EndZoneMode::thru);
        m.addItem (2, "T: MUTE (Silence + Block)", true, cur == sliderseq::EndZoneMode::block);
        m.addItem (3, "T: OFF (Disable Top Zone)", true, cur == sliderseq::EndZoneMode::off);
        m.setLookAndFeel (&mainLnf);
        juce::Component::SafePointer<TrackStrip> safe (this);
        m.showMenuAsync (juce::PopupMenu::Options().withTargetComponent (&topRouteBtn),
                         [safe] (int res) {
            if (safe == nullptr || res <= 0) return;
            const auto mode = res == 1 ? sliderseq::EndZoneMode::thru
                            : res == 2 ? sliderseq::EndZoneMode::block : sliderseq::EndZoneMode::off;
            safe->processor.setTrackTopMode (safe->index, mode);
            if (safe->onTracksModified) safe->onTracksModified();
        });
    }

    void showBottomModeMenu() {
        const auto snap = processor.snapshot();
        const auto cur = snap->sequence.tracks[static_cast<size_t> (index)].bottomMode;
        juce::PopupMenu m;
        m.addSectionHeader ("Bottom 0 End-Zone");
        m.addItem (1, "0: MUTE (Silence + Block)", true, cur == sliderseq::EndZoneMode::block);
        m.addItem (2, "0: THRU (Pass Live MIDI)", true, cur == sliderseq::EndZoneMode::thru);
        m.addItem (3, "0: OFF (Disable Bottom Zone)", true, cur == sliderseq::EndZoneMode::off);
        m.setLookAndFeel (&mainLnf);
        juce::Component::SafePointer<TrackStrip> safe (this);
        m.showMenuAsync (juce::PopupMenu::Options().withTargetComponent (&botRouteBtn),
                         [safe] (int res) {
            if (safe == nullptr || res <= 0) return;
            const auto mode = res == 1 ? sliderseq::EndZoneMode::block
                            : res == 2 ? sliderseq::EndZoneMode::thru : sliderseq::EndZoneMode::off;
            safe->processor.setTrackBottomMode (safe->index, mode);
            if (safe->onTracksModified) safe->onTracksModified();
        });
    }

    void showModShapeMenu() {
        const auto snap = processor.snapshot();
        const auto cur = snap->sequence.tracks[static_cast<size_t> (index)].modShape;
        juce::PopupMenu m;
        m.addSectionHeader ("Velocity Modulation Curve");
        for (int i = 0; i < 5; ++i) {
            const auto shape = static_cast<sliderseq::ModShape> (i);
            m.addItem (i + 1, sliderseq::modShapeLabel (shape), true, cur == shape);
        }
        m.setLookAndFeel (&mainLnf);
        juce::Component::SafePointer<TrackStrip> safe (this);
        m.showMenuAsync (juce::PopupMenu::Options().withTargetComponent (&modShapeBtn),
                         [safe] (int res) {
            if (safe == nullptr || res <= 0) return;
            SliderRhythmMidiProcessor::StateOp op;
            op.kind = SliderRhythmMidiProcessor::OpKind::setModShape;
            op.track = safe->index;
            op.arg0 = res - 1;
            safe->processor.applyUiOp (op);
            if (safe->onTracksModified) safe->onTracksModified();
        });
    }

    void showGridMenu() {
        const auto snap = processor.snapshot();
        const int curGrid = snap->sequence.tracks[static_cast<size_t> (index)]
                                .patterns[static_cast<size_t> (resolvedEditSlotIdx)].grid;
        juce::PopupMenu menu;
        menu.addSectionHeader ("Pattern Grid Size (Resets Length to Grid)");
        for (int gs : { 12, 16, 32, 48, 64 })
            menu.addItem (gs, juce::String (gs) + " Steps", true, curGrid == gs);
        menu.setLookAndFeel (&mainLnf);
        juce::Component::SafePointer<TrackStrip> safe (this);
        const int t = index;
        const int s = resolvedEditSlotIdx;
        menu.showMenuAsync (juce::PopupMenu::Options().withTargetComponent (&gridBtn),
                            [safe, t, s] (int result) {
            if (safe == nullptr || result <= 0) return;
            SliderRhythmMidiProcessor::StateOp op;
            op.kind = SliderRhythmMidiProcessor::OpKind::resizePattern;
            op.track = t;
            op.slotIndex = s;
            op.arg0 = result;
            safe->processor.applyUiOp (op);
            if (safe->onTracksModified) safe->onTracksModified();
        });
    }

    void showLoopMenu() {
        const auto snap = processor.snapshot();
        const int cur = snap->sequence.tracks[static_cast<size_t> (index)].loopStepsOverride;
        juce::PopupMenu m;
        m.addSectionHeader ("Non-Destructive Loop Steps Cap");
        m.addItem (100, "OFF (Use Pattern Length)", true, cur == 0);
        for (int v : { 2, 3, 4, 6, 8, 12, 16, 32 })
            m.addItem (v, juce::String (v) + " Steps", true, cur == v);
        m.setLookAndFeel (&mainLnf);
        juce::Component::SafePointer<TrackStrip> safe (this);
        m.showMenuAsync (juce::PopupMenu::Options().withTargetComponent (&loopBox),
                         [safe] (int res) {
            if (safe == nullptr || res == 0) return;
            const int val = (res == 100) ? 0 : res;
            safe->processor.setHostParamValue (safe->index, "loop_steps", static_cast<float> (val));
            if (safe->onTracksModified) safe->onTracksModified();
        });
    }

    void showGateMenu() {
        const auto snap = processor.snapshot();
        const int curIdx = sliderui::nearestGateIndex (snap->sequence.tracks[static_cast<size_t> (index)].gateTicks);
        juce::PopupMenu m;
        m.addSectionHeader ("Generated Note Gate Length");
        for (int i = 0; i < static_cast<int> (sliderui::kGateMenuLabels.size()); ++i)
            m.addItem (i + 1, sliderui::kGateMenuLabels[static_cast<size_t> (i)], true, curIdx == i);
        m.setLookAndFeel (&mainLnf);
        juce::Component::SafePointer<TrackStrip> safe (this);
        m.showMenuAsync (juce::PopupMenu::Options().withTargetComponent (&gateBox),
                         [safe] (int res) {
            if (safe == nullptr || res <= 0) return;
            SliderRhythmMidiProcessor::StateOp op;
            op.kind = SliderRhythmMidiProcessor::OpKind::setGateTicks;
            op.track = safe->index;
            op.darg = sliderui::kGateTicks[static_cast<size_t> (res - 1)];
            safe->processor.applyUiOp (op);
            if (safe->onTracksModified) safe->onTracksModified();
        });
    }

    void showChokeMenu() {
        const auto snap = processor.snapshot();
        const auto& tr = snap->sequence.tracks[static_cast<size_t> (index)];
        const uint16_t mask = tr.chokeMask;
        juce::PopupMenu m;
        m.addSectionHeader ("Tracks Choked When T" + juce::String (index + 1).paddedLeft ('0', 2) + " Hits");
        m.addItem (1, "None (Clear All)", true, mask == 0u);
        m.addSeparator();
        for (int i = 0; i < snap->sequence.trackCount; ++i) {
            if (i == index) continue;
            const bool on = (mask & static_cast<uint16_t> (1u << static_cast<unsigned> (i))) != 0u;
            m.addItem (10 + i, "T" + juce::String (i + 1).paddedLeft ('0', 2) + " "
                       + juce::String (snap->sequence.tracks[static_cast<size_t> (i)].name), true, on);
        }
        m.setLookAndFeel (&mainLnf);
        juce::Component::SafePointer<TrackStrip> safe (this);
        m.showMenuAsync (juce::PopupMenu::Options().withTargetComponent (&chokeBtn),
                         [safe, mask] (int res) {
            if (safe == nullptr || res <= 0) return;
            uint16_t nextMask = mask;
            if (res == 1) nextMask = 0u;
            else if (res >= 10 && res < 10 + sliderseq::maxTracks)
                nextMask ^= static_cast<uint16_t> (1u << static_cast<unsigned> (res - 10));
            SliderRhythmMidiProcessor::StateOp op;
            op.kind = SliderRhythmMidiProcessor::OpKind::setChokeMask;
            op.track = safe->index;
            op.arg0 = static_cast<int> (nextMask);
            safe->processor.applyUiOp (op);
            if (safe->onTracksModified) safe->onTracksModified();
        });
    }

    void showPatternMenu() {
        const auto state = processor.snapshot();
        const auto& track = state->sequence.tracks[static_cast<size_t> (index)];
        const int targetSlot = resolvedEditSlotIdx;
        const auto destination = patternpresets::trackFolder (juce::String (track.name), index);
        const auto curPat = track.patterns[static_cast<size_t> (targetSlot)];

        static constexpr int kBeatChoiceBase = 1000;

        juce::PopupMenu menu;
        std::vector<sliderseq::Pattern> choices;
        const auto addChoice = [&choices, &curPat] (juce::PopupMenu& section, const sliderseq::Pattern& beat, bool checkMatch) {
            choices.push_back (beat);
            const bool matched = checkMatch && trackpresets::patternsEqual (beat, curPat);
            section.addItem (kBeatChoiceBase + static_cast<int> (choices.size()) - 1, juce::String (beat.name), true, matched);
        };

        // Flatten this track's matching drum bank beats directly at Level 1.
        const int primaryBankIdx = sliderui::SlotMapPopover::findMatchingBankIndex (
            juce::String (track.name), index, shared->factoryTrackBanks);
        if (primaryBankIdx >= 0 && primaryBankIdx < static_cast<int> (shared->factoryTrackBanks.size())) {
            const auto& primaryBank = shared->factoryTrackBanks[static_cast<size_t> (primaryBankIdx)];
            menu.addSectionHeader (juce::String (primaryBank.name) + " Beats");
            for (const auto& beat : primaryBank.patterns)
                addChoice (menu, beat, true);
            menu.addSeparator();
        }

        menu.addItem (1, "Save Slot " + juce::String (targetSlot + 1) + " Beat As...");
        menu.addSeparator();

        juce::PopupMenu otherBanks;
        for (size_t b = 0; b < shared->factoryTrackBanks.size(); ++b) {
            if (static_cast<int> (b) == primaryBankIdx) continue;
            juce::PopupMenu beats;
            for (const auto& beat : shared->factoryTrackBanks[b].patterns) addChoice (beats, beat, false);
            otherBanks.addSubMenu (juce::String (shared->factoryTrackBanks[b].name), beats);
        }
        menu.addSubMenu ("Other Drum Banks", otherBanks);

        juce::PopupMenu user;
        const auto addSavedGroup = [&] (const juce::String& title, const juce::File& directory) {
            juce::PopupMenu beats;
            for (const auto& beat : patternpresets::load (directory)) addChoice (beats, beat, false);
            if (beats.getNumItems() > 0) user.addSubMenu (title, beats);
        };
        const auto root = patternpresets::folder();
        auto groups = root.findChildFiles (juce::File::findDirectories, false);
        std::sort (groups.begin(), groups.end(), [] (const auto& a, const auto& b) {
            return a.getFileName().compareNatural (b.getFileName()) < 0;
        });
        for (const auto& group : groups) addSavedGroup (group.getFileName(), group);
        addSavedGroup ("Unsorted (older presets)", root);
        menu.addSubMenu ("My Beats", user, user.getNumItems() > 0);

        menu.setLookAndFeel (&mainLnf);
        juce::Component::SafePointer<TrackStrip> safe (this);
        menu.showMenuAsync (juce::PopupMenu::Options().withTargetComponent (&patternNameBtn),
                            [safe, targetSlot, destination, choices = std::move (choices)] (int result) {
            if (safe == nullptr || result == 0) return;
            const int t = safe->index;
            if (result == 1) {
                safe->saveBeatAs (targetSlot, destination);
            } else if (result >= kBeatChoiceBase && result < kBeatChoiceBase + static_cast<int> (choices.size())) {
                const auto& beat = choices[static_cast<size_t> (result - kBeatChoiceBase)];
                safe->processor.editUndoable ("Load Beat: " + beat.name,
                                              SliderRhythmMidiProcessor::UndoScope::patternSlot, t, targetSlot,
                                              [t, targetSlot, beat] (auto& s) {
                    s.sequence.tracks[static_cast<size_t> (t)].patterns[static_cast<size_t> (targetSlot)] = beat;
                });
                if (safe->onTracksModified) safe->onTracksModified();
            }
        });
    }

    void saveBeatAs (int targetSlot, const juce::File& destination) {
        const auto snapNow = processor.snapshot();
        const auto curName = juce::String (snapNow->sequence.tracks[static_cast<size_t> (index)]
                                               .patterns[static_cast<size_t> (targetSlot)].name);
        auto dialog = std::make_unique<juce::AlertWindow> (
            "Save Beat Preset", "Name the beat from slot " + juce::String (targetSlot + 1) + ".",
            juce::MessageBoxIconType::NoIcon, dialogParent());
        dialog->setLookAndFeel (&mainLnf);
        dialog->addTextEditor ("name", curName, "Preset name");
        dialog->addButton ("Save", 1, juce::KeyPress (juce::KeyPress::returnKey));
        dialog->addButton ("Cancel", 0, juce::KeyPress (juce::KeyPress::escapeKey));
        auto* window = dialog.release();
        activeDialog = window;
        juce::Component::SafePointer<TrackStrip> safe (this);
        juce::Component::SafePointer<juce::AlertWindow> safeWin (window);
        window->enterModalState (true, juce::ModalCallbackFunction::create (
            [safe, safeWin, targetSlot, destination] (int result) {
                if (safeWin != nullptr) safeWin->setLookAndFeel (nullptr);
                if (safe == nullptr || safeWin == nullptr || result != 1) return;
                const auto name = safeWin->getTextEditorContents ("name").trim().substring (0, 48);
                if (name.isEmpty()) return;
                const auto live = safe->processor.snapshot();
                auto beat = live->sequence.tracks[static_cast<size_t> (safe->index)].patterns[static_cast<size_t> (targetSlot)];
                beat.name = name.toStdString();
                if (! patternpresets::save (beat, destination)) {
                    safe->showAnchoredAlert ("Could not save beat", "Check write access to the Pattern Presets folder.");
                    return;
                }
                const int t = safe->index;
                safe->processor.edit ([t, targetSlot, name] (auto& s) {
                    s.sequence.tracks[static_cast<size_t> (t)].patterns[static_cast<size_t> (targetSlot)].name = name.toStdString();
                });
                if (safe->onTracksModified) safe->onTracksModified();
            }), true);
    }

    void showTrackPresetAndOptionsMenu() {
        const auto state = processor.snapshot();
        const auto& track = state->sequence.tracks[static_cast<size_t> (index)];
        const auto& factories = shared->factoryTrackBanks;
        const auto users = shared->reloadUserTrackBanks();

        static constexpr int kFactoryTrackMenuBase = 100;
        static constexpr int kDuplicateExistingBase = 500;
        static constexpr int kUserTrackMenuBase = 10000;

        int matchedUserIdx = -1;
        juce::PopupMenu menu;
        menu.addSectionHeader (juce::String::fromUTF8 ("Track Bank Presets (12 Slots \xc2\xb7 Undoable)"));
        for (size_t i = 0; i < factories.size(); ++i)
            menu.addItem (kFactoryTrackMenuBase + static_cast<int> (i), juce::String (factories[i].name), true,
                          trackpresets::bankMatchesTrack (factories[i], track));

        if (! users.empty()) {
            menu.addSeparator();
            menu.addSectionHeader ("User Track Presets");
            for (size_t i = 0; i < users.size(); ++i) {
                const bool matched = trackpresets::bankMatchesTrack (users[i], track);
                if (matched && matchedUserIdx < 0) matchedUserIdx = static_cast<int> (i);
                menu.addItem (kUserTrackMenuBase + static_cast<int> (i), juce::String (users[i].name), true, matched);
            }
        }

        menu.addSeparator();
        menu.addItem (1, "Save Track Preset As...");
        const bool canDelete = matchedUserIdx >= 0;
        menu.addItem (2, canDelete ? ("Delete \"" + juce::String (users[static_cast<size_t> (matchedUserIdx)].name) + "\" (Move to Trash)")
                                   : "Delete Track Preset (Move to Trash)", canDelete);

        menu.addSeparator();
        menu.addSectionHeader ("Track Management");
        menu.addItem (10, "Rename Track...");
        menu.addItem (14, "Duplicate to New Track", state->sequence.trackCount < sliderseq::maxTracks);

        juce::PopupMenu dupExisting;
        for (int dst = 0; dst < state->sequence.trackCount; ++dst) {
            if (dst == index) continue;
            const auto& dt = state->sequence.tracks[static_cast<size_t> (dst)];
            dupExisting.addItem (kDuplicateExistingBase + dst, "Overwrite Track " + juce::String (dst + 1) + " (" + juce::String (dt.name) + ")...");
        }
        if (dupExisting.getNumItems() > 0)
            menu.addSubMenu ("Duplicate Into Existing Track", dupExisting);

        menu.addSeparator();
        menu.addItem (20, "Move Track Left", index > 0);
        menu.addItem (21, "Move Track Right", index + 1 < state->sequence.trackCount);
        menu.addItem (22, "Remove Track \"" + juce::String (track.name) + "\"", state->sequence.trackCount > 1);

        menu.setLookAndFeel (&mainLnf);
        juce::Component::SafePointer<TrackStrip> safe (this);
        const juce::String curTrackName (track.name);
        menu.showMenuAsync (juce::PopupMenu::Options().withTargetComponent (&titleButton),
                            [safe, users, matchedUserIdx, curTrackName] (int result) {
            if (safe == nullptr || result == 0) return;
            const int t = safe->index;
            if (result == 1) { safe->saveTrackPresetDialog(); return; }
            if (result == 2 && matchedUserIdx >= 0 && matchedUserIdx < static_cast<int> (users.size())) {
                if (trackpresets::deleteUserBank (users[static_cast<size_t> (matchedUserIdx)])) {
                    safe->shared->reloadUserTrackBanks();
                    if (safe->onTracksModified) safe->onTracksModified();
                }
                return;
            }
            if (result == 10) { safe->renameTrackDialog (curTrackName); return; }
            if (result == 14) {
                safe->processor.duplicateTrackToNew (t);
                if (safe->onTracksModified) safe->onTracksModified();
                return;
            }
            if (result == 20) { if (safe->onCloseAllNotePickers) safe->onCloseAllNotePickers(); safe->processor.reorderTrack (t, t - 1); if (safe->onTracksModified) safe->onTracksModified(); return; }
            if (result == 21) { if (safe->onCloseAllNotePickers) safe->onCloseAllNotePickers(); safe->processor.reorderTrack (t, t + 1); if (safe->onTracksModified) safe->onTracksModified(); return; }
            if (result == 22) { if (safe->onCloseAllNotePickers) safe->onCloseAllNotePickers(); safe->processor.removeTrackAt (t); if (safe->onTracksModified) safe->onTracksModified(); return; }

            if (result >= kFactoryTrackMenuBase && result < kFactoryTrackMenuBase + static_cast<int> (safe->shared->factoryTrackBanks.size())) {
                const auto bank = safe->shared->factoryTrackBanks[static_cast<size_t> (result - kFactoryTrackMenuBase)];
                safe->processor.editUndoable ("Load Bank: " + bank.name,
                                              SliderRhythmMidiProcessor::UndoScope::singleTrack, t, 0,
                                              [t, bank] (auto& s) {
                    auto& tr = s.sequence.tracks[static_cast<size_t> (t)];
                    trackpresets::applyToTrack (bank, tr);
                    tr.name = bank.name;
                });
                if (safe->onTracksModified) safe->onTracksModified();
                return;
            }
            if (result >= kDuplicateExistingBase && result < kDuplicateExistingBase + sliderseq::maxTracks) {
                safe->confirmDuplicateIntoExisting (t, result - kDuplicateExistingBase);
                return;
            }
            if (result >= kUserTrackMenuBase && result < kUserTrackMenuBase + static_cast<int> (users.size())) {
                const auto bank = users[static_cast<size_t> (result - kUserTrackMenuBase)];
                safe->processor.editUndoable ("Load User Bank: " + bank.name,
                                              SliderRhythmMidiProcessor::UndoScope::singleTrack, t, 0,
                                              [t, bank] (auto& s) {
                    auto& tr = s.sequence.tracks[static_cast<size_t> (t)];
                    trackpresets::applyToTrack (bank, tr);
                    tr.name = bank.name;
                });
                if (safe->onTracksModified) safe->onTracksModified();
            }
        });
    }

    void confirmDuplicateIntoExisting (int srcIdx, int dstIdx) {
        const auto snap = processor.snapshot();
        const juce::String srcName (snap->sequence.tracks[static_cast<size_t> (srcIdx)].name);
        const juce::String dstName (snap->sequence.tracks[static_cast<size_t> (dstIdx)].name);
        auto dialog = std::make_unique<juce::AlertWindow> (
            "Overwrite Track " + juce::String (dstIdx + 1) + "?",
            "Replace all 12 pattern slots, note, and routing on Track " + juce::String (dstIdx + 1) + " (" + dstName
                + ") with Track " + juce::String (srcIdx + 1) + " (" + srcName + ")? You can undo this afterwards.",
            juce::MessageBoxIconType::WarningIcon, dialogParent());
        dialog->setLookAndFeel (&mainLnf);
        dialog->addButton ("Overwrite", 1, juce::KeyPress (juce::KeyPress::returnKey));
        dialog->addButton ("Duplicate to New Track", 2);
        dialog->addButton ("Cancel", 0, juce::KeyPress (juce::KeyPress::escapeKey));
        auto* window = dialog.release();
        activeDialog = window;
        juce::Component::SafePointer<TrackStrip> safe (this);
        juce::Component::SafePointer<juce::AlertWindow> safeWin (window);
        window->enterModalState (true, juce::ModalCallbackFunction::create (
            [safe, safeWin, srcIdx, dstIdx] (int res) {
                if (safeWin != nullptr) safeWin->setLookAndFeel (nullptr);
                if (safe == nullptr || res == 0) return;
                if (res == 1) safe->processor.duplicateTrackInto (srcIdx, dstIdx);
                else if (res == 2) safe->processor.duplicateTrackToNew (srcIdx);
                if (safe->onTracksModified) safe->onTracksModified();
            }), true);
    }

    void renameTrackDialog (const juce::String& currentName) {
        auto dialog = std::make_unique<juce::AlertWindow> (
            "Rename Track", "Enter name for Track " + juce::String (index + 1) + ".",
            juce::MessageBoxIconType::NoIcon, dialogParent());
        dialog->setLookAndFeel (&mainLnf);
        dialog->addTextEditor ("name", currentName, "Track name");
        dialog->addButton ("OK", 1, juce::KeyPress (juce::KeyPress::returnKey));
        dialog->addButton ("Cancel", 0, juce::KeyPress (juce::KeyPress::escapeKey));
        auto* window = dialog.release();
        activeDialog = window;
        juce::Component::SafePointer<TrackStrip> safe (this);
        juce::Component::SafePointer<juce::AlertWindow> safeWin (window);
        window->enterModalState (true, juce::ModalCallbackFunction::create (
            [safe, safeWin] (int result) {
                if (safeWin != nullptr) safeWin->setLookAndFeel (nullptr);
                if (safe == nullptr || safeWin == nullptr || result != 1) return;
                const auto newName = safeWin->getTextEditorContents ("name").trim().substring (0, 24);
                if (newName.isEmpty()) return;
                const int t = safe->index;
                safe->processor.edit ([t, newName] (auto& s) {
                    s.sequence.tracks[static_cast<size_t> (t)].name = newName.toStdString();
                });
                if (safe->onTracksModified) safe->onTracksModified();
            }), true);
    }

    void saveTrackPresetDialog() {
        const auto snap = processor.snapshot();
        const auto& track = snap->sequence.tracks[static_cast<size_t> (index)];
        auto dialog = std::make_unique<juce::AlertWindow> (
            "Save Track Preset",
            "Save all 12 pattern slots from Track " + juce::String (index + 1) + " (" + juce::String (track.name) + ").",
            juce::MessageBoxIconType::NoIcon, dialogParent());
        dialog->setLookAndFeel (&mainLnf);
        dialog->addTextEditor ("name", juce::String (track.name) + " Bank", "Track preset name");
        dialog->addButton ("Save", 1, juce::KeyPress (juce::KeyPress::returnKey));
        dialog->addButton ("Cancel", 0, juce::KeyPress (juce::KeyPress::escapeKey));
        auto* window = dialog.release();
        activeDialog = window;
        juce::Component::SafePointer<TrackStrip> safe (this);
        juce::Component::SafePointer<juce::AlertWindow> safeWin (window);
        window->enterModalState (true, juce::ModalCallbackFunction::create (
            [safe, safeWin] (int result) {
                if (safeWin != nullptr) safeWin->setLookAndFeel (nullptr);
                if (safe == nullptr || safeWin == nullptr || result != 1) return;
                const auto name = safeWin->getTextEditorContents ("name").trim().substring (0, 32);
                if (name.isEmpty()) return;
                const auto cur = safe->processor.snapshot();
                auto bank = trackpresets::captureFromTrack (
                    cur->sequence.tracks[static_cast<size_t> (safe->index)], {}, name.toStdString(), false);
                if (! trackpresets::saveUserBank (bank)) {
                    safe->showAnchoredAlert ("Could not save track preset", "Check write access to the Track Presets folder.");
                    return;
                }
                safe->shared->reloadUserTrackBanks();
                if (safe->onTracksModified) safe->onTracksModified();
            }), true);
    }

    void showAnchoredAlert (const juce::String& title, const juce::String& body) {
        auto dialog = std::make_unique<juce::AlertWindow> (title, body, juce::MessageBoxIconType::WarningIcon, dialogParent());
        dialog->setLookAndFeel (&mainLnf);
        dialog->addButton ("OK", 1, juce::KeyPress (juce::KeyPress::returnKey));
        auto* window = dialog.release();
        activeDialog = window;
        juce::Component::SafePointer<juce::AlertWindow> safeWin (window);
        window->enterModalState (true, juce::ModalCallbackFunction::create ([safeWin] (int) {
            if (safeWin != nullptr) safeWin->setLookAndFeel (nullptr);
        }), true);
    }

    SliderRhythmMidiProcessor& processor;
    int index;
    slidertheme::ThemeLookAndFeel& mainLnf;
    sliderui::ZoneFaderLookAndFeel& faderLnf;
    juce::SharedResourcePointer<SharedAppState> shared;
    juce::Component::SafePointer<juce::AlertWindow> activeDialog;

    bool suppressCallbacks = false;
    bool slotDragging = false;
    bool focused = false;
    bool compactLayout = false;
    bool isAudible = true;
    bool playingMatchesEditing = true;
    bool cachedSlotDimmed = false;
    bool macroDragActive = false;
    int macroDragZoneIdx = -1;
    std::optional<sliderseq::MacroTarget> hoveredDropTarget;
    int resolvedEditSlotIdx = sliderseq::defaultTrackSlot - 1;
    int dragPinnedSlotIdx = -1;
    int cachedBadgeKind = 0;
    int cachedMacroColourKind = 0;
    int cachedVelVal = 100;
    int cachedModAmtVal = 0;
    int cachedSwgVal = 100;
    int cachedGlobalSwing = 0;
    int cachedEffSlot = sliderseq::defaultTrackSlot;
    float cachedVelScale = 1.0f;
    sliderseq::Track cachedTrack {};
    sliderseq::EffectiveTrackParams cachedEffTrack {};

    int noteRowY = 28, noteRowH = 20, chLabelX = 166, headerBandBottomY = 51, macroBandBottomY = 103;
    int macroRowY = 55, rateRowY = 429, soundRowY = 457, patRowY = 519, paramRowAY = 547, paramRowBY = 576;

    std::optional<SliderRhythmMidiProcessor::Snapshot> dragBeforeSnap;
    juce::String cachedTrackNum, cachedSlotHero, cachedSlotSub, cachedMacroStatus, cachedParkedBadge;

    sliderui::TrackTitleButton titleButton;
    SlotDisplayButton slotDisplayBtn;
    sliderui::ControlButton muteButton { "M" }, soloButton { "S" }, modShapeBtn, gridBtn, editMacroBtn;
    sliderui::MacroDragBadge macroDragBadge;
    juce::TextButton topRouteBtn, botRouteBtn, midRouteBtn;
    juce::TextButton patternNameBtn, clearBtn, chokeBtn;
    sliderui::GlyphButton shiftLeftBtn, shiftRightBtn;
    sliderui::ControlSlider slot, noteBox, channelBox, macroDial, velocityDial, modAmtDial, swingDial;
    sliderui::ControlSlider lenBox, loopBox, gateBox, velScaleBox;
    sliderui::StepGrid stepGrid;
    std::array<sliderui::ControlButton, 5> rateButtons;
    std::unique_ptr<sliderui::GestureSafeSliderAttachment> macroAttachment, velocityAttachment, modAmtAttachment, swingAttachment, loopAttachment;
};

// Scalable root canvas holding the 2-row header, multi-track stage viewport, popovers, and MIDI Map overlay.
class SliderRhythmMidiEditor::RootCanvas final : public juce::Component,
                                                 public juce::DragAndDropContainer {
public:
    RootCanvas (SliderRhythmMidiProcessor& proc,
                slidertheme::ThemeLookAndFeel& lnfIn,
                juce::SharedResourcePointer<SharedAppState> sharedIn,
                juce::Viewport& vp)
        : processor (proc), lnf (lnfIn), shared (sharedIn), viewport (vp),
          presetPrev (sliderui::glyphs::Kind::chevronLeft, "Previous Kit"),
          presetNext (sliderui::glyphs::Kind::chevronRight, "Next Kit"),
          undoBtn (sliderui::glyphs::Kind::undoArrow, "Undo"),
          redoBtn (sliderui::glyphs::Kind::redoArrow, "Redo"),
          settingsBtn (sliderui::glyphs::Kind::gear, "Settings") {
        setWantsKeyboardFocus (false);
        setMouseClickGrabsKeyboardFocus (false);
        auto bindWheel = [this] (sliderui::ControlSlider& comp, sliderui::ControlSlider::WheelMode mode) {
            comp.wheelMode = mode;
            comp.allowVerticalWheel = [this] { return shared->verticalWheel.load (std::memory_order_relaxed); };
            comp.allowHorizontalWheel = [this] { return shared->horizontalWheel.load (std::memory_order_relaxed); };
        };

        for (juce::TextButton* b : { static_cast<juce::TextButton*> (&presetPrev), &presetNameBtn, static_cast<juce::TextButton*> (&presetNext), &presetSaveBtn,
                                     static_cast<juce::TextButton*> (&undoBtn), static_cast<juce::TextButton*> (&redoBtn), &scaleBtn,
                                     static_cast<juce::TextButton*> (&themeBtn), static_cast<juce::TextButton*> (&settingsBtn),
                                     &addTrack, &unmuteAll, &unsoloAll, &learnBtn, &midiMapBtn, &unmappedModeBtn, &playbackMode }) {
            addAndMakeVisible (*b);
        }

        presetPrev.setTooltip ("Load previous Kit Mapping preset");
        presetNext.setTooltip ("Load next Kit Mapping preset");
        presetSaveBtn.setButtonText ("SAVE KIT");
        presetSaveBtn.getProperties().set ("style", "command");
        presetNameBtn.getProperties().set ("plainText", true);
        presetNameBtn.getProperties().set ("dropdown", true);
        presetNameBtn.setTooltip ("Load, save, revert, or delete Kit Mapping Presets (* means modified from saved kit)");
        presetSaveBtn.setTooltip ("Save current Kit Mapping (notes, channels, zones, routing, macro zones) - does not save pattern steps");

        scaleBtn.getProperties().set ("style", "command");
        scaleBtn.setTooltip ("Change UI zoom scale (75% / 85% / 100% / 125%)");
        themeBtn.getProperties().set ("style", "command");
        themeBtn.setTooltip ("Switch between Dark and Light appearance");
        settingsBtn.setTooltip ("Settings: MIDI Input Channel Match & Scroll Wheel / Trackpad behavior");

        for (auto* cmd : { &addTrack, &unmuteAll, &unsoloAll, &learnBtn, &midiMapBtn, &unmappedModeBtn, &playbackMode })
            cmd->getProperties().set ("style", "command");

        addTrack.setButtonText ("+TRK");
        addTrack.setTooltip ("Add a new drum track (up to 16 tracks)");
        unmuteAll.setButtonText ("UNMUTE");
        unmuteAll.setTooltip ("Unmute all muted tracks (red LED lights when any track is muted)");
        unsoloAll.setButtonText ("UNSOLO");
        unsoloAll.setTooltip ("Clear solo on all tracks (cyan LED lights when any track is soloed)");
        learnBtn.setButtonText ("LEARN");
        learnBtn.setTooltip ("Click LEARN, then click any control and move a hardware CC or pad");
        midiMapBtn.setButtonText ("MIDI MAP");
        midiMapBtn.setTooltip ("Inspect, unbind, or configure hardware MIDI CC & Note pad bindings");
        unmappedModeBtn.setButtonText ("OTHER: THRU");
        unmappedModeBtn.setTooltip ("Unmapped incoming MIDI notes (not assigned to any track): THRU passes them through; MUTE blocks them (sustain/panic still pass)");
        playbackMode.setButtonText ("BYPASS");
        playbackMode.setTooltip ("Global Bypass - when lit, pauses all pattern generation and passes all incoming MIDI straight through");

        globalSwingDial.setSliderStyle (juce::Slider::RotaryHorizontalVerticalDrag);
        globalSwingDial.setTextBoxStyle (juce::Slider::NoTextBox, false, 0, 0);
        globalSwingDial.setRange (-100, 100, 1);
        globalSwingDial.setDoubleClickReturnValue (true, 0.0);
        globalSwingDial.setTooltip ("Global Swing / Shuffle (-100% early pull .. 0% straight .. +100% late swing)");
        bindWheel (globalSwingDial, sliderui::ControlSlider::WheelMode::continuousKnob);
        addAndMakeVisible (globalSwingDial);
        globalSwingAttachment = std::make_unique<sliderui::GestureSafeSliderAttachment> (
            processor.parameters(), SliderRhythmMidiProcessor::globalSwingParamId(), globalSwingDial);

        swingGridBtn.getProperties().set ("style", "command");
        swingGridBtn.setButtonText ("16TH");
        swingGridBtn.setTooltip ("Swing grid base: 16TH (shifts 2nd & 4th 16ths) or 8TH (shifts offbeat 8ths)");
        addAndMakeVisible (swingGridBtn);

        addAndMakeVisible (globalSwingScope);
        dragMidi = std::make_unique<sliderui::MidiDragHandle>();
        addAndMakeVisible (*dragMidi);
        addAndMakeVisible (viewport);
        sliderui::disableKeyboardFocusTree (*this);
    }

    ~RootCanvas() override {
        globalSwingAttachment.reset();
    }

    bool keyPressed (const juce::KeyPress&) override { return false; }
    bool keyStateChanged (bool) override { return false; }

    struct HeaderLayout {
        int wordW = 208;
        int div1X = 224;
        int presetLabelX = 230;
        int presetLabelW = 24;
        int presetPrevX = 256;
        int presetNameW = 190;
        int presetSaveW = 66;
        int div2X = 572;
        int statusX = 580;
        int rightClusterW = 177;
        int swingDisplayX = 92;
        int swingDisplayW = 56;
        int gridBtnX = 152;
        int gridBtnW = 40;
        int scopeX = 196;
        int scopeW = 142;
        int swingDivX = 344;
    };

    static HeaderLayout computeHeaderLayout (int w) noexcept {
        HeaderLayout hl;
        const int fullCols = dotmatrix::kFont5x8.measureCols (juce::String (JucePlugin_Name).toUpperCase());
        const int shortCols = dotmatrix::kFont5x8.measureCols ("SLIDER RHYTHM");
        const int fullW = static_cast<int> (std::ceil (static_cast<float> (fullCols) * dotmatrix::kDotPitch)) + 12;
        const int shortW = static_cast<int> (std::ceil (static_cast<float> (shortCols) * dotmatrix::kDotPitch)) + 12;
        hl.wordW = (w >= 980) ? std::min (222, fullW) : std::min (170, shortW);
        hl.div1X = 10 + hl.wordW + 6;
        hl.presetLabelX = hl.div1X + 6;
        hl.presetLabelW = 24;
        hl.presetPrevX = hl.presetLabelX + hl.presetLabelW + 2;
        hl.presetNameW = (w >= 1100) ? 190 : std::clamp (w - 714, 136, 190);
        hl.presetSaveW = (w >= 980) ? 66 : 62;
        hl.div2X = hl.presetPrevX + 24 + 2 + hl.presetNameW + 2 + 24 + 2 + hl.presetSaveW + 6;
        hl.statusX = hl.div2X + 8;
        hl.rightClusterW = 177;
        hl.scopeW = std::clamp (w - 786, 74, 142);
        hl.swingDivX = hl.scopeX + hl.scopeW + 6;
        return hl;
    }

    void setOverlayAlert (bool active, const juce::String& text, bool cancelable) {
        if (overlayAlertActive == active && overlayAlertText == text && overlayAlertCancelable == cancelable)
            return;
        overlayAlertActive = active;
        overlayAlertText = text;
        overlayAlertCancelable = cancelable;
        const bool showKitControls = ! overlayAlertActive;
        presetPrev.setVisible (showKitControls);
        presetNameBtn.setVisible (showKitControls);
        presetNext.setVisible (showKitControls);
        presetSaveBtn.setVisible (showKitControls);
        repaint (0, 0, getWidth(), 36);
    }

    void paint (juce::Graphics& g) override {
        const auto& p = lnf.currentPalette();
        const int w = getWidth();
        const int h = getHeight();
        const auto hl = computeHeaderLayout (w);
        const auto micro = lnf.fontMicro();

        g.fillAll (p.chassis);
        g.setColour (p.panelWell);
        g.fillRect (0, 0, w, 36);
        g.setColour (p.chassis);
        g.fillRect (0, 36, w, kHeaderHeight - 36);

        g.setColour (p.hairline);
        g.drawHorizontalLine (36, 0.0f, static_cast<float> (w));
        g.drawHorizontalLine (kHeaderHeight - 1, 0.0f, static_cast<float> (w));

        const juce::Rectangle<int> wordBox (10, 6, hl.wordW, 24);
        const int availWordCols = std::max (1, static_cast<int> (std::floor (static_cast<float> (wordBox.getWidth() - 6) / dotmatrix::kDotPitch)));
        const auto fullTitle = juce::String (JucePlugin_Name).toUpperCase();
        const auto displayTitle = dotmatrix::kFont5x8.measureCols (fullTitle) <= availWordCols
            ? fullTitle
            : (dotmatrix::kFont5x8.measureCols ("SLIDER RHYTHM") <= availWordCols
                ? juce::String ("SLIDER RHYTHM")
                : juce::String ("SLIDER"));
        wordmarkCache.paint (g, wordBox, dotmatrix::kFont5x8, displayTitle, p.lcdWordmark,
                             sliderui::displayStyleFor (p), juce::Justification::centred, true);

        g.setColour (p.hairline);
        g.drawVerticalLine (hl.div1X, 7.0f, 29.0f);

        const int rightStart = w - hl.rightClusterW;
        if (! overlayAlertActive) {
            g.setColour (p.mutedInk);
            g.setFont (micro);
            g.drawText ("KIT", hl.presetLabelX, 7, hl.presetLabelW, 22, juce::Justification::centredLeft, false);

            g.setColour (p.hairline);
            g.drawVerticalLine (hl.div2X, 7.0f, 29.0f);

            const int statusAvailW = rightStart - hl.statusX - 18;
            if (statusAvailW >= 36) {
                g.setColour (statusLamp);
                g.fillEllipse (static_cast<float> (hl.statusX), 14.5f, 7.0f, 7.0f);
                const auto font = lnf.fontControl();
                g.setFont (font);
                g.setColour (statusLamp == p.mutedInk ? p.mutedInk : p.ink);
                juce::String chosen = statusCandidates.isEmpty() ? statusText : statusCandidates[statusCandidates.size() - 1];
                for (const auto& cand : statusCandidates) {
                    if (juce::GlyphArrangement::getStringWidth (font, cand) <= static_cast<float> (statusAvailW)) {
                        chosen = cand;
                        break;
                    }
                }
                g.drawText (chosen, hl.statusX + 12, 7, statusAvailW, 22, juce::Justification::centredLeft, false);
            }
        } else {
            const juce::Rectangle<float> banner (
                static_cast<float> (hl.div1X + 4), 5.0f,
                static_cast<float> (std::max (120, rightStart - hl.div1X - 12)), 26.0f);
            g.setColour (p.orange);
            g.fillRoundedRectangle (banner, 2.5f);
            g.setColour (p.onAccent);
            g.setFont (lnf.fontControl());
            const bool showCancelHint = overlayAlertCancelable && banner.getWidth() >= 360.0f;
            const int hintW = showCancelHint ? 104 : 0;
            g.drawFittedText (overlayAlertText,
                              banner.toNearestInt().withTrimmedLeft (10).withTrimmedRight (10 + hintW),
                              juce::Justification::centredLeft, 1, 0.92f);
            if (showCancelHint) {
                g.setFont (micro);
                g.setColour (p.onAccent.withAlpha (0.78f));
                g.drawText ("CLICK TO CANCEL",
                            banner.toNearestInt().withTrimmedRight (8).removeFromRight (hintW),
                            juce::Justification::centredRight, false);
            }
        }

        g.setColour (p.hairline);
        g.drawVerticalLine (rightStart - 4, 7.0f, 29.0f);

        g.setFont (micro);
        g.setColour (p.mutedInk);
        g.drawText ("GLOBAL", 10, 42, 46, 14, juce::Justification::centredLeft);
        g.drawText ("SWING", 10, 55, 46, 14, juce::Justification::centredLeft);

        const auto swingCol = globalSwingValue == 0 ? p.lcdNeutral
                            : (globalSwingValue > 0 ? p.lcdCyan : p.lcdAccent);
        swingDisplayCache.paint (g, { hl.swingDisplayX, 41, hl.swingDisplayW, 30 }, dotmatrix::kFont6x12,
                                 sliderui::formatSwingText (globalSwingValue), swingCol,
                                 sliderui::displayStyleFor (p), juce::Justification::centred, true);

        g.setColour (p.hairline);
        g.drawVerticalLine (hl.swingDivX, 41.0f, static_cast<float> (kHeaderHeight - 5));

        g.setColour (p.hairline);
        g.drawRect (0, 0, w, h, 1);
    }

    void resized() override {
        const int w = getWidth();
        const auto hl = computeHeaderLayout (w);

        int px = hl.presetPrevX;
        presetPrev.setBounds (px, 6, 24, 24); px += 26;
        presetNameBtn.setBounds (px, 6, hl.presetNameW, 24); px += hl.presetNameW + 2;
        presetNext.setBounds (px, 6, 24, 24); px += 26;
        presetSaveBtn.setBounds (px, 6, hl.presetSaveW, 24);

        // Compact vector icon cluster on Row 1 right (177px total)
        constexpr int undoW = 26;
        constexpr int scaleW = 44;
        constexpr int themeW = 28;
        constexpr int cfgW = 28;
        int rx = w - 6;
        settingsBtn.setBounds (rx - cfgW, 6, cfgW, 24); rx -= cfgW + 3;
        themeBtn.setBounds (rx - themeW, 6, themeW, 24); rx -= themeW + 3;
        scaleBtn.setBounds (rx - scaleW, 6, scaleW, 24); rx -= scaleW + 5;
        redoBtn.setBounds (rx - undoW, 6, undoW, 24); rx -= undoW + 2;
        undoBtn.setBounds (rx - undoW, 6, undoW, 24);

        globalSwingDial.setBounds (58, 41, 30, 30);
        swingGridBtn.setBounds (hl.gridBtnX, 41, hl.gridBtnW, 30);
        globalSwingScope.setBounds (hl.scopeX, 41, hl.scopeW, 30);

        const int barStart = hl.swingDivX + 8;
        const int barAvail = std::max (200, w - barStart - 8);
        const std::array<std::pair<juce::Component*, int>, 8> items {{
            { &addTrack, 50 },
            { &unmuteAll, 66 },
            { &unsoloAll, 66 },
            { &learnBtn, 60 },
            { &midiMapBtn, 78 },
            { &unmappedModeBtn, 94 },
            { &playbackMode, 66 },
            { dragMidi.get(), 114 }
        }};
        int baseSum = 0;
        for (const auto& item : items) baseSum += item.second;
        int bx = barStart;
        const int by = 44;
        const int bh = 24;
        if (barAvail >= baseSum) {
            const int extra = (barAvail - baseSum) / static_cast<int> (items.size());
            const int rem = (barAvail - baseSum) % static_cast<int> (items.size());
            for (size_t i = 0; i < items.size(); ++i) {
                const int bw = items[i].second + extra + (static_cast<int> (i) < rem ? 1 : 0);
                if (items[i].first != nullptr) items[i].first->setBounds (bx + 1, by, bw - 2, bh);
                bx += bw;
            }
        } else {
            const int barEnd = barStart + barAvail;
            for (size_t i = 0; i < items.size(); ++i) {
                const int bw = (i + 1 == items.size())
                    ? std::max (28, barEnd - bx)
                    : std::max (28, items[i].second * barAvail / baseSum);
                if (items[i].first != nullptr) items[i].first->setBounds (bx + 1, by, bw - 2, bh);
                bx += bw;
            }
        }
    }

    void mouseDown (const juce::MouseEvent&) override {
        if (onCancelLearn) onCancelLearn();
    }

    void applyTheme (const slidertheme::ThemePalette& p) {
        globalSwingDial.setColour (juce::Slider::rotarySliderFillColourId, p.orange);
        if (dragMidi) dragMidi->setPalette (p);
        themeBtn.repaint();
        repaint();
    }

    std::function<void()> onCancelLearn;
    SliderRhythmMidiProcessor& processor;
    slidertheme::ThemeLookAndFeel& lnf;
    juce::SharedResourcePointer<SharedAppState> shared;
    juce::Viewport& viewport;

    sliderui::GlyphButton presetPrev, presetNext, undoBtn, redoBtn, settingsBtn;
    juce::TextButton presetNameBtn, presetSaveBtn, scaleBtn;
    sliderui::ThemeToggleButton themeBtn;
    juce::TextButton addTrack, unmuteAll, unsoloAll, learnBtn, midiMapBtn, unmappedModeBtn, playbackMode, swingGridBtn;
    sliderui::ControlSlider globalSwingDial;
    sliderui::GlobalSwingScope globalSwingScope;
    std::unique_ptr<sliderui::MidiDragHandle> dragMidi;
    std::unique_ptr<sliderui::GestureSafeSliderAttachment> globalSwingAttachment;

    dotmatrix::CachedPanel wordmarkCache, swingDisplayCache;
    juce::String statusText;
    juce::StringArray statusCandidates;
    juce::String overlayAlertText;
    bool overlayAlertActive = false;
    bool overlayAlertCancelable = false;
    juce::Colour statusLamp;
    int globalSwingValue = 0;
    sliderseq::SwingGrid globalSwingGrid = sliderseq::SwingGrid::sixteenth;
};

SliderRhythmMidiEditor::SliderRhythmMidiEditor (SliderRhythmMidiProcessor& owner)
    : AudioProcessorEditor (&owner), processor (owner), uiPrefs (sharedState->currentPrefs()) {
    setWantsKeyboardFocus (false);
    setMouseClickGrabsKeyboardFocus (false);
    lastSeenPrefsGen = sharedState->prefsGeneration.load (std::memory_order_acquire);
    lastSeenDiskStamp = uiprefs::diskRevisionStamp();
    mainLnf.applyPalette (slidertheme::ThemePalette::forMode (uiPrefs.darkMode));
    faderLnf.applyPalette (slidertheme::ThemePalette::forMode (uiPrefs.darkMode));
    setLookAndFeel (&mainLnf);

    viewport.setScrollBarsShown (true, true);
    viewport.setScrollBarThickness (kScrollBarH);
    viewport.setViewedComponent (&stripContent, false);

    rootCanvas = std::make_unique<RootCanvas> (processor, mainLnf, sharedState, viewport);
    rootCanvas->onCancelLearn = [this] {
        if (! choosingLearnTarget && processor.getLearnTarget() < 0) return;
        choosingLearnTarget = false;
        processor.cancelMidiLearn();
        scheduleAsyncRefresh();
    };
    addAndMakeVisible (*rootCanvas);
    rootCanvas->addMouseListener (this, true);

    rootCanvas->globalSwingDial.interceptLearn = [this] {
        if (! choosingLearnTarget && processor.getLearnTarget() < 0) return false;
        choosingLearnTarget = false;
        processor.armMidiLearn (0, SliderRhythmMidiProcessor::globalSwing);
        scheduleAsyncRefresh();
        return true;
    };
    rootCanvas->globalSwingDial.onValueChange = [this] {
        const int val = static_cast<int> (std::lround (rootCanvas->globalSwingDial.getValue()));
        rootCanvas->globalSwingValue = val;
        rootCanvas->globalSwingScope.setSwing (val, rootCanvas->globalSwingGrid, mainLnf.currentPalette(), mainLnf.getUiScale());
        rootCanvas->repaint (0, 36, rootCanvas->getWidth(), kHeaderHeight - 36);
        for (auto& strip : strips)
            if (strip != nullptr && strip->isVisible())
                strip->setGlobalSwingVisual (val);
    };
    rootCanvas->swingGridBtn.onClick = [this] {
        if (choosingLearnTarget) {
            choosingLearnTarget = false;
            showTransientNotice ("SWING GRID CANNOT BE MIDI LEARNED");
            scheduleAsyncRefresh();
            return;
        }
        const auto next = (rootCanvas->globalSwingGrid == sliderseq::SwingGrid::sixteenth)
            ? sliderseq::SwingGrid::eighth
            : sliderseq::SwingGrid::sixteenth;
        processor.setSwingGrid (next);
        rootCanvas->globalSwingGrid = next;
        rootCanvas->globalSwingScope.setSwing (rootCanvas->globalSwingValue, next, mainLnf.currentPalette(), mainLnf.getUiScale());
        scheduleAsyncRefresh();
    };

    rootCanvas->presetPrev.onClick = [this] { stepMappingPreset (-1); };
    rootCanvas->presetNext.onClick = [this] { stepMappingPreset (+1); };
    rootCanvas->presetNameBtn.onClick = [this] { showMappingPresetMenu(); };
    rootCanvas->presetSaveBtn.onClick = [this] { saveActiveMappingPreset(); };

    rootCanvas->undoBtn.onClick = [this] {
        if (processor.undo()) scheduleAsyncRefresh();
    };
    rootCanvas->redoBtn.onClick = [this] {
        if (processor.redo()) scheduleAsyncRefresh();
    };

    rootCanvas->scaleBtn.onClick = [this] {
        juce::PopupMenu m;
        for (int s : { 75, 85, 100, 125 })
            m.addItem (s, juce::String (s) + "%", true, uiPrefs.scalePercent == s);
        m.setLookAndFeel (&mainLnf);
        juce::Component::SafePointer<SliderRhythmMidiEditor> safe (this);
        m.showMenuAsync (juce::PopupMenu::Options().withTargetComponent (&rootCanvas->scaleBtn),
                         [safe] (int result) {
            if (safe == nullptr || result <= 0) return;
            const int clamped = uiprefs::clampScalePercent (result);
            const bool actuallyChanged = (clamped != safe->uiPrefs.scalePercent);
            bool ok = false;
            safe->uiPrefs = safe->sharedState->updatePrefs ([clamped] (auto& s) { s.scalePercent = clamped; }, &ok);
            if (! ok) return;
            safe->lastSeenPrefsGen = safe->sharedState->prefsGeneration.load (std::memory_order_acquire);
            safe->lastSeenDiskStamp = uiprefs::diskRevisionStamp();
            safe->applyThemeAndScale (actuallyChanged);
        });
    };

    rootCanvas->themeBtn.onClick = [this] {
        const bool nextDark = ! uiPrefs.darkMode;
        bool ok = false;
        uiPrefs = sharedState->updatePrefs ([nextDark] (auto& s) { s.darkMode = nextDark; }, &ok);
        if (! ok) return;
        lastSeenPrefsGen = sharedState->prefsGeneration.load (std::memory_order_acquire);
        lastSeenDiskStamp = uiprefs::diskRevisionStamp();
        applyThemeAndScale (false);
    };

    rootCanvas->settingsBtn.onClick = [this] { showSettingsMenu(); };

    rootCanvas->dragMidi->getLabelText = [this] {
        const juce::String unit = (exportBars == 1) ? " BAR" : " BARS";
        if (exportFocusedTrackOnly)
            return "T" + juce::String (focusedTrackIndex + 1) + juce::String::fromUTF8 (" \xc2\xb7 ") + juce::String (exportBars) + unit;
        return "MIDI " + juce::String (exportBars) + unit;
    };
    rootCanvas->dragMidi->onCreateFile = [this] () -> juce::File {
        const auto snap = processor.snapshot();
        const auto dir = juce::File::getSpecialLocation (juce::File::tempDirectory).getChildFile ("SliderRhythmMidiClips");
        if (dir.createDirectory().failed()) return {};
        const auto file = dir.getChildFile ("SliderRhythm_" + juce::String (exportBars) + "bar_"
                                            + juce::String (juce::Time::currentTimeMillis()) + "_"
                                            + juce::Uuid().toString().substring (0, 8) + ".mid");
        const double startTick = (exportMatchLoopPhase && processor.hasValidLoopRange())
            ? processor.getLastLoopStartTick() : 0.0;
        const int trackFilter = exportFocusedTrackOnly ? focusedTrackIndex : -1;
        if (! midiexporter::writeMidiFile (snap->sequence, file, exportBars, processor.getLastKnownBpm(),
                                           processor.getLastTimeSigNumerator(), processor.getLastTimeSigDenominator(),
                                           startTick, trackFilter))
            return {};
        return file;
    };
    rootCanvas->dragMidi->onOpenMenu = [this] { showExportMenu(); };

    rootCanvas->addTrack.onClick = [this] {
        if (shownTrackCount >= sliderseq::maxTracks) return;
        SliderRhythmMidiProcessor::StateOp op;
        op.kind = SliderRhythmMidiProcessor::OpKind::setTrackCount;
        op.arg0 = std::min (sliderseq::maxTracks, processor.snapshot()->sequence.trackCount + 1);
        processor.applyUiOp (op);
        const auto snap = processor.snapshot();
        syncStripCount (*snap);
        refreshHeaderState (*snap);
        if (! strips.empty()) {
            viewport.setViewPosition (std::max (0, strips.back()->getRight() - viewport.getViewWidth()),
                                      viewport.getViewPositionY());
        }
    };
    rootCanvas->unmuteAll.onClick = [this] { processor.unmuteAllTracks(); scheduleAsyncRefresh(); };
    rootCanvas->unsoloAll.onClick = [this] { processor.unsoloAllTracks(); scheduleAsyncRefresh(); };
    rootCanvas->learnBtn.onClick = [this] {
        if (choosingLearnTarget || processor.getLearnTarget() >= 0) {
            choosingLearnTarget = false;
            processor.cancelMidiLearn();
        } else {
            processor.cancelNotePickerCapture();
            choosingLearnTarget = true;
        }
        scheduleAsyncRefresh();
    };
    rootCanvas->midiMapBtn.onClick = [this] { toggleMidiMapOverlay(); };
    rootCanvas->unmappedModeBtn.onClick = [this] {
        const auto cur = processor.snapshot()->sequence.unmappedMode;
        const auto next = (cur == sliderseq::UnmappedRouteMode::thru)
            ? sliderseq::UnmappedRouteMode::block : sliderseq::UnmappedRouteMode::thru;
        SliderRhythmMidiProcessor::StateOp op;
        op.kind = SliderRhythmMidiProcessor::OpKind::setUnmappedMode;
        op.arg0 = static_cast<int> (next);
        processor.applyUiOp (op);
        scheduleAsyncRefresh();
    };
    rootCanvas->playbackMode.onClick = [this] {
        const auto current = processor.snapshot()->playbackMode;
        const auto next = (current == sliderseq::PlaybackMode::thru)
            ? sliderseq::PlaybackMode::gen : sliderseq::PlaybackMode::thru;
        SliderRhythmMidiProcessor::StateOp op;
        op.kind = SliderRhythmMidiProcessor::OpKind::setPlaybackMode;
        op.arg0 = static_cast<int> (next);
        processor.applyUiOp (op);
        scheduleAsyncRefresh();
    };

    setResizable (true, true);
    const auto initialSnap = processor.snapshot();
    syncStripCount (*initialSnap);
    applyThemeAndScale (true);
    sliderui::disableKeyboardFocusTree (*this);
    startTimerHz (60);
}

SliderRhythmMidiEditor::~SliderRhythmMidiEditor() {
    stopTimer();
    closeAllNotePickers();
    if (rootCanvas != nullptr)
        rootCanvas->removeMouseListener (this);
    if (activeDialog != nullptr)
        activeDialog->exitModalState (0);
    midiMapPanel.reset();
    strips.clear();
    stripContent.removeAllChildren();
    viewport.setViewedComponent (nullptr, false);
    rootCanvas.reset();
    setLookAndFeel (nullptr);
}

int SliderRhythmMidiEditor::getFocusedTrackIndex() const noexcept {
    return focusedTrackIndex;
}

void SliderRhythmMidiEditor::setFocusedTrackIndex (int trackIndex) {
    const auto snap = processor.snapshot();
    const int clamped = std::clamp (trackIndex, 0, std::max (0, snap->sequence.trackCount - 1));
    focusedTrackIndex = clamped;
    for (size_t i = 0; i < strips.size(); ++i)
        strips[i]->refresh (*snap, static_cast<int> (i) == focusedTrackIndex);
    if (rootCanvas && rootCanvas->dragMidi)
        rootCanvas->dragMidi->repaint();
}

std::unique_ptr<sliderui::NotePickerPopover> SliderRhythmMidiEditor::createNotePickerForTrack (int trackIndex) {
    if (trackIndex < 0 || trackIndex >= static_cast<int> (strips.size()))
        return nullptr;
    return strips[static_cast<size_t> (trackIndex)]->createNotePickerComponent();
}

std::unique_ptr<sliderui::MacroEditorPopover> SliderRhythmMidiEditor::createMacroEditorForTrack (int trackIndex) {
    if (trackIndex < 0 || trackIndex >= static_cast<int> (strips.size()))
        return nullptr;
    return strips[static_cast<size_t> (trackIndex)]->createMacroEditorComponent();
}

std::unique_ptr<sliderui::SlotMapPopover> SliderRhythmMidiEditor::createSlotMapForTrack (int trackIndex) {
    if (trackIndex < 0 || trackIndex >= static_cast<int> (strips.size()))
        return nullptr;
    return strips[static_cast<size_t> (trackIndex)]->createSlotMapComponent();
}

void SliderRhythmMidiEditor::scheduleAsyncRefresh() {
    juce::Component::SafePointer<SliderRhythmMidiEditor> safe (this);
    juce::MessageManager::callAsync ([safe] {
        if (safe == nullptr) return;
        safe->lastSeenVersion = 0;
        safe->timerCallback();
    });
}

void SliderRhythmMidiEditor::showTransientNotice (const juce::String& text) {
    transientNotice = text;
    transientNoticeUntilMs = juce::Time::currentTimeMillis() + 2400;
    refreshHeaderStatusText (cachedAllThru);
}

void SliderRhythmMidiEditor::showAnchoredWarning (const juce::String& title, const juce::String& body) {
    auto dialog = std::make_unique<juce::AlertWindow> (title, body, juce::MessageBoxIconType::WarningIcon, rootCanvas.get());
    dialog->setLookAndFeel (&mainLnf);
    dialog->addButton ("OK", 1, juce::KeyPress (juce::KeyPress::returnKey));
    auto* window = dialog.release();
    activeDialog = window;
    juce::Component::SafePointer<juce::AlertWindow> safeWin (window);
    window->enterModalState (true, juce::ModalCallbackFunction::create ([safeWin] (int) {
        if (safeWin != nullptr) safeWin->setLookAndFeel (nullptr);
    }), true);
}

void SliderRhythmMidiEditor::applyThemeAndScale (bool resizeWindow) {
    const auto p = slidertheme::ThemePalette::forMode (uiPrefs.darkMode);
    const float scale = static_cast<float> (uiPrefs.scalePercent) / 100.0f;
    mainLnf.setUiScale (scale);
    faderLnf.setUiScale (scale);
    mainLnf.applyPalette (p);
    faderLnf.applyPalette (p);

    const auto& displays = juce::Desktop::getInstance().getDisplays();
    const auto* display = displays.getDisplayForRect (getScreenBounds());
    if (display == nullptr) display = displays.getPrimaryDisplay();
    const int maxScreenW = display != nullptr ? std::max (640, static_cast<int> (display->userBounds.getWidth()) - 40) : 1600;
    const bool isLogicAu = (processor.wrapperType == juce::AudioProcessor::wrapperType_AudioUnit
                            && juce::PluginHostType().isLogic());
    // Logic Pro AU adds ~144pt of host plugin chrome and spawns new windows around y=275 (~245pt below menubar).
    // Reserving 395pt in Logic keeps initial & reopened windows 100% above the Dock on 1080p displays (565 + 144 = 709pt,
    // bottom y=984 <= 990) while keeping full height on 1440p/4K displays and still letting users drag taller anytime.
    const int screenReserveH = isLogicAu ? 395 : 150;
    const int maxScreenH = display != nullptr
        ? std::max (kMinLogicalH, static_cast<int> (display->userBounds.getHeight()) - screenReserveH)
        : 900;

    const int minPhysW = std::min (maxScreenW, static_cast<int> (std::lround (kMinLogicalW * scale)));
    const int minPhysH = std::min (maxScreenH, static_cast<int> (std::lround (kMinLogicalH * scale)));
    setResizeLimits (minPhysW, minPhysH,
                     static_cast<int> (std::lround (kMaxLogicalW * scale)),
                     static_cast<int> (std::lround (kMaxLogicalH * scale)));

    if (rootCanvas) {
        rootCanvas->setTransform (juce::AffineTransform::scale (scale));
        rootCanvas->applyTheme (p);
        rootCanvas->scaleBtn.setButtonText (juce::String (uiPrefs.scalePercent) + "%");
        rootCanvas->themeBtn.setTooltip (uiPrefs.darkMode ? "Switch to Light appearance" : "Switch to Dark appearance");
        rootCanvas->presetPrev.setColour (juce::TextButton::textColourOffId, p.mutedInk);
        rootCanvas->presetNext.setColour (juce::TextButton::textColourOffId, p.mutedInk);
        rootCanvas->settingsBtn.setColour (juce::TextButton::textColourOffId, p.mutedInk);
    }

    const auto snap = processor.snapshot();
    for (size_t i = 0; i < strips.size(); ++i)
        strips[i]->applyTheme (*snap, static_cast<int> (i) == focusedTrackIndex);
    if (midiMapPanel)
        midiMapPanel->refreshFromProcessor();
    if (activeNotePickerPtr != nullptr)
        activeNotePickerPtr->refreshTheme();
    if (activeMacroEditorPtr != nullptr)
        activeMacroEditorPtr->refreshTheme();
    if (activeSlotMapPtr != nullptr)
        activeSlotMapPtr->refreshTheme();
    if (activePopoverFrame != nullptr)
        activePopoverFrame->repaint();
    if (activeDialog != nullptr) {
        activeDialog->setLookAndFeel (&mainLnf);
        activeDialog->repaint();
    }

    if (resizeWindow) {
        const int desiredPhysH = std::min (maxScreenH, static_cast<int> (std::ceil (kDefaultLogicalH * scale)));
        const int targetLogicalW = std::max (kMinLogicalW, std::min (shownTrackCount, 5) * kDefaultPerformStripW + 2);
        const int desiredPhysW = std::min (maxScreenW, static_cast<int> (std::ceil (targetLogicalW * scale)));
        setSize (std::max (minPhysW, desiredPhysW), std::max (minPhysH, desiredPhysH));
    }

    resized();
    refreshHeaderState (*snap);
    repaint();
}

void SliderRhythmMidiEditor::syncStripCount (const SliderRhythmMidiProcessor::Snapshot& snap) {
    const int targetCount = std::clamp (snap.sequence.trackCount, 1, sliderseq::maxTracks);
    while (static_cast<int> (strips.size()) > targetCount) {
        stripContent.removeChildComponent (strips.back().get());
        strips.pop_back();
    }
    while (static_cast<int> (strips.size()) < targetCount) {
        const int idx = static_cast<int> (strips.size());
        auto strip = std::make_unique<TrackStrip> (processor, idx, mainLnf, faderLnf, sharedState, snap);
        strip->onControlLearn = [this] (int track, SliderRhythmMidiProcessor::Control control) {
            if (! choosingLearnTarget && processor.getLearnTarget() < 0) return false;
            choosingLearnTarget = false;
            processor.armMidiLearn (track, control);
            scheduleAsyncRefresh();
            return true;
        };
        strip->isPickingLearn = [this] { return choosingLearnTarget; };
        strip->onTransientNotice = [this] (const juce::String& msg) { showTransientNotice (msg); };
        strip->onCancelLearn = [this] {
            if (! choosingLearnTarget) return;
            choosingLearnTarget = false;
            scheduleAsyncRefresh();
        };
        strip->onSelectTrack = [this] (int t) { setFocusedTrackIndex (t); };
        strip->onRequestDialogParent = [this] { return rootCanvas.get(); };
        strip->onCopyPattern = [this] (const sliderseq::Pattern& pat) { patternClipboard = pat; };
        strip->onGetClipboard = [this] { return patternClipboard; };
        strip->onTracksModified = [this] { scheduleAsyncRefresh(); };
        strip->onCloseAllNotePickers = [this] { closeAllNotePickers(); };
        strip->onOpenNotePicker = [this] (int trackIdx, juce::Component& anchor) {
            openNotePickerForTrack (trackIdx, anchor);
        };
        strip->onOpenMacroEditor = [this] (int trackIdx, juce::Component& anchor) {
            openMacroEditorForTrack (trackIdx, anchor);
        };
        strip->onOpenSlotMap = [this] (int trackIdx, juce::Component& anchor) {
            openSlotMapForTrack (trackIdx, anchor);
        };
        strip->isMacroEditorOpenForTrack = [this] (int trackIdx) {
            return activePopoverKind == ActivePopoverKind::macroEditor && activePopoverTrack == trackIdx;
        };
        strip->isSlotMapOpenForTrack = [this] (int trackIdx) {
            return activePopoverKind == ActivePopoverKind::slotMap && activePopoverTrack == trackIdx;
        };
        strip->onMacroZonesUpdated = [this] {
            if (activeMacroEditorPtr != nullptr)
                activeMacroEditorPtr->syncFromProcessor (true);
        };
        strip->getPreferredPickerMode = [this] { return notePickerMode; };
        strip->getPreferredPickerAudition = [this] { return notePickerAudition; };
        strip->onPickerPrefsChanged = [this] (sliderui::NotePickerPopover::Mode m, bool aud) {
            notePickerMode = m;
            notePickerAudition = aud;
        };
        stripContent.addAndMakeVisible (*strip);
        sliderui::disableKeyboardFocusTree (*strip);
        strips.push_back (std::move (strip));
    }

    shownTrackCount = targetCount;
    if (activePopoverTrack >= shownTrackCount)
        closeAllNotePickers();
    if (focusedTrackIndex >= shownTrackCount)
        focusedTrackIndex = std::max (0, shownTrackCount - 1);
    for (size_t i = 0; i < strips.size(); ++i)
        strips[i]->refresh (snap, static_cast<int> (i) == focusedTrackIndex);

    resized();
    lastSeenVersion = snap.snapshotVersion;
}

void SliderRhythmMidiEditor::closeAllNotePickers() {
    const int prevTrack = activePopoverTrack;
    const auto prevKind = activePopoverKind;
    if (activeNotePickerPtr != nullptr) {
        activeNotePickerPtr->detachFromHost();
        activeNotePickerPtr = nullptr;
    }
    if (activeMacroEditorPtr != nullptr) {
        activeMacroEditorPtr->detachFromHost();
        activeMacroEditorPtr = nullptr;
    }
    if (activeSlotMapPtr != nullptr) {
        activeSlotMapPtr->detachFromHost();
        activeSlotMapPtr = nullptr;
    }
    if (activePopoverFrame != nullptr) {
        if (rootCanvas != nullptr)
            rootCanvas->removeChildComponent (activePopoverFrame.get());
        activePopoverFrame.reset();
    }
    activePopoverKind = ActivePopoverKind::none;
    activePopoverTrack = -1;
    activePopoverAnchor = nullptr;
    if ((prevKind == ActivePopoverKind::macroEditor || prevKind == ActivePopoverKind::slotMap)
        && prevTrack >= 0 && prevTrack < static_cast<int> (strips.size()))
        strips[static_cast<size_t> (prevTrack)]->refresh (*processor.snapshot(), prevTrack == focusedTrackIndex);
}

void SliderRhythmMidiEditor::openNotePickerForTrack (int trackIndex, juce::Component& anchor) {
    tooltipWindow.hideTip();
    const bool toggleClose = (activePopoverKind == ActivePopoverKind::notePicker && activePopoverTrack == trackIndex);
    closeAllNotePickers();
    if (toggleClose || rootCanvas == nullptr) return;
    auto picker = createNotePickerForTrack (trackIndex);
    if (picker == nullptr) return;

    juce::Component::SafePointer<SliderRhythmMidiEditor> safe (this);
    picker->onRequestClose = [safe] {
        if (safe != nullptr) safe->closeAllNotePickers();
    };
    activeNotePickerPtr = picker.get();
    activePopoverKind = ActivePopoverKind::notePicker;
    activePopoverTrack = trackIndex;
    activePopoverAnchor = &anchor;
    activePopoverFrame = std::make_unique<FloatingPopoverFrame> (std::move (picker), mainLnf);
    rootCanvas->addAndMakeVisible (*activePopoverFrame);
    sliderui::disableKeyboardFocusTree (*activePopoverFrame);
    positionActivePopover();
    activePopoverFrame->toFront (false);
}

void SliderRhythmMidiEditor::openMacroEditorForTrack (int trackIndex, juce::Component& anchor) {
    tooltipWindow.hideTip();
    const bool toggleClose = (activePopoverKind == ActivePopoverKind::macroEditor && activePopoverTrack == trackIndex);
    closeAllNotePickers();
    if (toggleClose || rootCanvas == nullptr) return;
    auto editorPop = createMacroEditorForTrack (trackIndex);
    if (editorPop == nullptr) return;

    juce::Component::SafePointer<SliderRhythmMidiEditor> safe (this);
    editorPop->onRequestClose = [safe] {
        if (safe != nullptr) safe->closeAllNotePickers();
    };
    editorPop->onPreferredSizeChanged = [safe] {
        if (safe == nullptr || safe->activePopoverFrame == nullptr) return;
        safe->activePopoverFrame->syncSizeFromInner();
        safe->positionActivePopover();
    };
    activeMacroEditorPtr = editorPop.get();
    activePopoverKind = ActivePopoverKind::macroEditor;
    activePopoverTrack = trackIndex;
    activePopoverAnchor = &anchor;
    activePopoverFrame = std::make_unique<FloatingPopoverFrame> (std::move (editorPop), mainLnf);
    rootCanvas->addAndMakeVisible (*activePopoverFrame);
    sliderui::disableKeyboardFocusTree (*activePopoverFrame);
    positionActivePopover();
    activePopoverFrame->toFront (false);
    if (trackIndex >= 0 && trackIndex < static_cast<int> (strips.size()))
        strips[static_cast<size_t> (trackIndex)]->refresh (*processor.snapshot(), trackIndex == focusedTrackIndex);
}

void SliderRhythmMidiEditor::openSlotMapForTrack (int trackIndex, juce::Component& anchor) {
    tooltipWindow.hideTip();
    const bool toggleClose = (activePopoverKind == ActivePopoverKind::slotMap && activePopoverTrack == trackIndex);
    closeAllNotePickers();
    if (toggleClose || rootCanvas == nullptr) return;
    auto slotPop = createSlotMapForTrack (trackIndex);
    if (slotPop == nullptr) return;

    juce::Component::SafePointer<SliderRhythmMidiEditor> safe (this);
    slotPop->onRequestClose = [safe] {
        if (safe != nullptr) safe->closeAllNotePickers();
    };
    slotPop->onPreferredSizeChanged = [safe] {
        if (safe == nullptr || safe->activePopoverFrame == nullptr) return;
        safe->activePopoverFrame->syncSizeFromInner();
        safe->positionActivePopover();
    };
    activeSlotMapPtr = slotPop.get();
    activePopoverKind = ActivePopoverKind::slotMap;
    activePopoverTrack = trackIndex;
    activePopoverAnchor = &anchor;
    activePopoverFrame = std::make_unique<FloatingPopoverFrame> (std::move (slotPop), mainLnf);
    rootCanvas->addAndMakeVisible (*activePopoverFrame);
    sliderui::disableKeyboardFocusTree (*activePopoverFrame);
    positionActivePopover();
    activePopoverFrame->toFront (false);
    if (trackIndex >= 0 && trackIndex < static_cast<int> (strips.size()))
        strips[static_cast<size_t> (trackIndex)]->refresh (*processor.snapshot(), trackIndex == focusedTrackIndex);
}

void SliderRhythmMidiEditor::positionActivePopover() {
    if (activePopoverFrame == nullptr || rootCanvas == nullptr) return;
    activePopoverFrame->syncSizeFromInner();
    const int frameW = activePopoverFrame->getWidth();
    const int frameH = activePopoverFrame->getHeight();
    const int pad = FloatingPopoverFrame::kShadowPad;
    const int contentW = frameW - pad * 2;
    const int contentH = frameH - pad * 2;
    const int rootW = rootCanvas->getWidth();
    const int rootH = rootCanvas->getHeight();

    juce::Rectangle<int> stripRect;
    if (activePopoverTrack >= 0 && activePopoverTrack < static_cast<int> (strips.size()))
        stripRect = rootCanvas->getLocalArea (strips[static_cast<size_t> (activePopoverTrack)].get(),
                                              strips[static_cast<size_t> (activePopoverTrack)]->getLocalBounds());
    const juce::Rectangle<int> anchorRect = (activePopoverAnchor != nullptr)
        ? rootCanvas->getLocalArea (activePopoverAnchor.getComponent(), activePopoverAnchor->getLocalBounds())
        : stripRect;

    int contentX = 8;
    int contentY = kHeaderHeight + 6;
    if ((activePopoverKind == ActivePopoverKind::macroEditor || activePopoverKind == ActivePopoverKind::slotMap)
        && ! stripRect.isEmpty()) {
        // Place beside the owning TrackStrip (right preferred, else left) so its fader & knobs stay uncovered!
        const int rightX = stripRect.getRight() + 6;
        const int leftX = stripRect.getX() - contentW - 6;
        if (rightX + contentW <= rootW - 6)
            contentX = rightX;
        else if (leftX >= 6)
            contentX = leftX;
        else if (rootW - stripRect.getRight() >= stripRect.getX())
            contentX = std::max (6, rootW - contentW - 6);
        else
            contentX = 6;
        contentY = anchorRect.getCentreY() - contentH / 2;
    } else if (! anchorRect.isEmpty()) {
        contentX = anchorRect.getCentreX() - contentW / 2;
        contentY = anchorRect.getBottom() + 4;
        if (contentY + contentH > rootH - 6)
            contentY = anchorRect.getY() - contentH - 4;
    }

    contentX = std::clamp (contentX, 6, std::max (6, rootW - contentW - 6));
    contentY = std::clamp (contentY, kHeaderHeight + 4, std::max (kHeaderHeight + 4, rootH - contentH - 6));
    activePopoverFrame->setTopLeftPosition (contentX - pad, contentY - pad);
}

void SliderRhythmMidiEditor::mouseDown (const juce::MouseEvent& event) {
    if (activePopoverFrame == nullptr) return;
    auto* target = event.eventComponent;
    if (target == nullptr) return;
    if (target == activePopoverFrame.get() || activePopoverFrame->isParentOf (target))
        return;
    if (activePopoverAnchor != nullptr
        && (target == activePopoverAnchor.getComponent() || activePopoverAnchor->isParentOf (target)))
        return;
    // Keep MacroEditorPopover open while twisting the owning track's MACRO knob or dragging its bind badge.
    if (activePopoverKind == ActivePopoverKind::macroEditor
        && activePopoverTrack >= 0 && activePopoverTrack < static_cast<int> (strips.size())) {
        auto* strip = strips[static_cast<size_t> (activePopoverTrack)].get();
        auto* dial = strip->getMacroDialComponent();
        auto* badge = strip->getMacroDragBadgeComponent();
        if (target == dial || dial->isParentOf (target) || target == badge || badge->isParentOf (target))
            return;
    }
    // Keep SlotMapPopover open while riding the owning track's fader or clicking its dot-matrix slot display.
    if (activePopoverKind == ActivePopoverKind::slotMap
        && activePopoverTrack >= 0 && activePopoverTrack < static_cast<int> (strips.size())) {
        auto* strip = strips[static_cast<size_t> (activePopoverTrack)].get();
        auto* fader = strip->getSlotFaderComponent();
        auto* disp = strip->getSlotDisplayComponent();
        if (target == fader || fader->isParentOf (target)
            || target == disp || disp->isParentOf (target))
            return;
    }
    closeAllNotePickers();
}

void SliderRhythmMidiEditor::stepMappingPreset (int delta) {
    closeAllNotePickers();
    const auto list = mappingpresets::allPresets();
    if (list.empty()) return;
    const auto curSnap = processor.snapshot();
    const auto curId = curSnap->activeMappingPreset.id;
    int idx = 0;
    for (size_t i = 0; i < list.size(); ++i) {
        if (list[i].id == curId) { idx = static_cast<int> (i); break; }
    }
    const int next = (idx + delta + static_cast<int> (list.size())) % static_cast<int> (list.size());
    const bool dirty = ! mappingpresets::matchesState (curSnap->activeMappingPreset, curSnap->sequence);
    processor.loadMappingPreset (list[static_cast<size_t> (next)]);
    if (dirty)
        showTransientNotice ("SWITCHED KIT MAP (UNDO AVAILABLE)");
    const auto snap = processor.snapshot();
    syncStripCount (*snap);
    refreshHeaderState (*snap);
}

void SliderRhythmMidiEditor::saveActiveMappingPreset() {
    const auto snap = processor.snapshot();
    auto active = snap->activeMappingPreset;
    if (! active.isFactory && active.file == juce::File {}) {
        uint64_t diskHash = 0;
        active.file = mappingpresets::findUserPresetFileById (active.id, mappingpresets::folder(), &diskHash);
        if (active.diskContentHash == 0) active.diskContentHash = diskHash;
    }

    if (active.isFactory || ! active.file.existsAsFile()) {
        saveMappingPresetDialog (true);
        return;
    }

    if (mappingpresets::hasDiskConflict (active)) {
        auto dialog = std::make_unique<juce::AlertWindow> (
            "Mapping Preset Modified Externally",
            "\"" + juce::String (active.name) + "\" was updated on disk by another instance. Save as a new copy to keep both edits, or overwrite?",
            juce::MessageBoxIconType::WarningIcon, rootCanvas.get());
        dialog->setLookAndFeel (&mainLnf);
        dialog->addButton ("Save As New Copy", 1, juce::KeyPress (juce::KeyPress::returnKey));
        dialog->addButton ("Overwrite Disk File", 2);
        dialog->addButton ("Cancel", 0, juce::KeyPress (juce::KeyPress::escapeKey));
        auto* window = dialog.release();
        activeDialog = window;
        juce::Component::SafePointer<SliderRhythmMidiEditor> safe (this);
        juce::Component::SafePointer<juce::AlertWindow> safeWin (window);
        window->enterModalState (true, juce::ModalCallbackFunction::create ([safe, safeWin, active] (int res) {
            if (safeWin != nullptr) safeWin->setLookAndFeel (nullptr);
            if (safe == nullptr || res == 0) return;
            if (res == 1) { safe->saveMappingPresetDialog (true); return; }
            if (res == 2) {
                const auto cur = safe->processor.snapshot();
                auto updated = mappingpresets::captureFromState (cur->sequence, active.id, active.name, false);
                updated.file = active.file;
                if (mappingpresets::saveUserPreset (updated)) {
                    safe->processor.setActiveMappingPresetBaseline (updated);
                    safe->scheduleAsyncRefresh();
                } else {
                    safe->showAnchoredWarning ("Could not overwrite mapping preset", "Check folder permissions.");
                }
            }
        }), true);
        return;
    }

    auto updated = mappingpresets::captureFromState (snap->sequence, active.id, active.name, false);
    updated.file = active.file;
    if (mappingpresets::saveUserPreset (updated)) {
        processor.setActiveMappingPresetBaseline (updated);
        scheduleAsyncRefresh();
    } else {
        showAnchoredWarning ("Could not overwrite mapping preset",
                             "Failed writing " + updated.file.getFullPathName() + ". Check folder permissions.");
    }
}

void SliderRhythmMidiEditor::showMappingPresetMenu() {
    const auto snap = processor.snapshot();
    auto active = snap->activeMappingPreset;
    const bool dirty = ! mappingpresets::matchesState (active, snap->sequence);
    const auto factories = mappingpresets::factoryPresets();
    const auto users = mappingpresets::loadUserPresets();
    if (! active.isFactory && active.file == juce::File {}) {
        for (const auto& u : users) {
            if (u.id == active.id) {
                active.file = u.file;
                if (active.diskContentHash == 0) active.diskContentHash = u.diskContentHash;
                break;
            }
        }
    }

    static constexpr int kFactoryMappingMenuBase = 100;
    static constexpr int kUserMappingMenuBase = 10000;

    juce::PopupMenu menu;
    menu.addSectionHeader ("Factory Kit Mapping Presets");
    for (size_t i = 0; i < factories.size(); ++i)
        menu.addItem (kFactoryMappingMenuBase + static_cast<int> (i), juce::String (factories[i].name), true,
                      active.id == factories[i].id);

    if (! users.empty()) {
        menu.addSeparator();
        menu.addSectionHeader ("User Kit Mapping Presets");
        for (size_t i = 0; i < users.size(); ++i)
            menu.addItem (kUserMappingMenuBase + static_cast<int> (i), juce::String (users[i].name), true,
                          active.id == users[i].id);
    }

    menu.addSeparator();
    if (! active.isFactory)
        menu.addItem (2, "Save Kit As...");
    menu.addItem (3, "Revert to \"" + juce::String (active.name) + "\"", dirty);
    menu.addItem (4, "Delete \"" + juce::String (active.name) + "\" (Move to Trash)", ! active.isFactory && active.file.existsAsFile());

    menu.setLookAndFeel (&mainLnf);
    juce::Component::SafePointer<SliderRhythmMidiEditor> safe (this);
    menu.showMenuAsync (juce::PopupMenu::Options().withTargetComponent (&rootCanvas->presetNameBtn),
                        [safe, factories, users, active] (int result) {
        if (safe == nullptr || result == 0) return;
        if (result == 1) {
            safe->saveActiveMappingPreset();
        } else if (result == 2) {
            safe->saveMappingPresetDialog (true);
        } else if (result == 3) {
            safe->closeAllNotePickers();
            safe->processor.loadMappingPreset (active);
            const auto updatedSnap = safe->processor.snapshot();
            safe->syncStripCount (*updatedSnap);
            safe->refreshHeaderState (*updatedSnap);
        } else if (result == 4) {
            if (mappingpresets::deleteUserPreset (active)) {
                safe->processor.setActiveMappingPresetBaseline (mappingpresets::makeDefaultKitPreset());
                safe->scheduleAsyncRefresh();
            }
        } else if (result >= kFactoryMappingMenuBase && result < kFactoryMappingMenuBase + static_cast<int> (factories.size())) {
            safe->closeAllNotePickers();
            safe->processor.loadMappingPreset (factories[static_cast<size_t> (result - kFactoryMappingMenuBase)]);
            const auto updatedSnap = safe->processor.snapshot();
            safe->syncStripCount (*updatedSnap);
            safe->refreshHeaderState (*updatedSnap);
        } else if (result >= kUserMappingMenuBase && result < kUserMappingMenuBase + static_cast<int> (users.size())) {
            safe->closeAllNotePickers();
            safe->processor.loadMappingPreset (users[static_cast<size_t> (result - kUserMappingMenuBase)]);
            const auto updatedSnap = safe->processor.snapshot();
            safe->syncStripCount (*updatedSnap);
            safe->refreshHeaderState (*updatedSnap);
        }
    });
}

void SliderRhythmMidiEditor::saveMappingPresetDialog (bool) {
    const auto snap = processor.snapshot();
    auto dialog = std::make_unique<juce::AlertWindow> (
        "Save Kit Mapping Preset",
        "Saves track layout, notes, channels, fader zones, routing (TOP/MID/0), macro modes, choke, and swing %.",
        juce::MessageBoxIconType::NoIcon, rootCanvas.get());
    dialog->setLookAndFeel (&mainLnf);
    dialog->addTextEditor ("name", juce::String (snap->activeMappingPreset.name) + " Custom", "Preset name");
    dialog->addButton ("Save", 1, juce::KeyPress (juce::KeyPress::returnKey));
    dialog->addButton ("Cancel", 0, juce::KeyPress (juce::KeyPress::escapeKey));
    auto* window = dialog.release();
    activeDialog = window;
    juce::Component::SafePointer<SliderRhythmMidiEditor> safe (this);
    juce::Component::SafePointer<juce::AlertWindow> safeWin (window);
    window->enterModalState (true, juce::ModalCallbackFunction::create (
        [safe, safeWin] (int result) {
            if (safeWin != nullptr) safeWin->setLookAndFeel (nullptr);
            if (safe == nullptr || safeWin == nullptr || result != 1) return;
            const auto name = safeWin->getTextEditorContents ("name").trim().substring (0, 48);
            if (name.isEmpty()) return;
            const auto cur = safe->processor.snapshot();
            auto preset = mappingpresets::captureFromState (cur->sequence, {}, name.toStdString(), false);
            if (! mappingpresets::saveUserPreset (preset)) {
                safe->showAnchoredWarning ("Could not save kit mapping preset", "Check write access to the Mapping Presets folder.");
                return;
            }
            safe->processor.setActiveMappingPresetBaseline (preset);
            safe->scheduleAsyncRefresh();
        }), true);
}

void SliderRhythmMidiEditor::showExportMenu() {
    const auto snap = processor.snapshot();
    const juce::String focusName = juce::String (snap->sequence.tracks[static_cast<size_t> (focusedTrackIndex)].name);
    juce::PopupMenu m;
    m.addSectionHeader ("MIDI Pattern Snapshot Export (Drag Handle to DAW)");
    for (int b : { 1, 2, 4, 8 })
        m.addItem (b, "Length: " + juce::String (b) + (b == 1 ? " Bar" : " Bars"), true, exportBars == b);
    m.addSeparator();
    m.addSectionHeader ("Export Scope");
    m.addItem (20, "All Audible Tracks (Respects Mute / Solo)", true, ! exportFocusedTrackOnly);
    m.addItem (21, "Focused Track Only: T" + juce::String (focusedTrackIndex + 1) + " " + focusName + " (Ignores Solo)",
               true, exportFocusedTrackOnly);
    m.addSeparator();
    m.addSectionHeader ("Phase Alignment");
    m.addItem (30, "Start From Beat 1 (Tick 0)", true, ! exportMatchLoopPhase);
    m.addItem (31, "Match Host Loop Start Phase", processor.hasValidLoopRange(), exportMatchLoopPhase);

    m.setLookAndFeel (&mainLnf);
    juce::Component::SafePointer<SliderRhythmMidiEditor> safe (this);
    m.showMenuAsync (juce::PopupMenu::Options().withTargetComponent (rootCanvas->dragMidi.get()),
                     [safe] (int result) {
        if (safe == nullptr || result <= 0) return;
        if (result == 1 || result == 2 || result == 4 || result == 8) safe->exportBars = result;
        else if (result == 20) safe->exportFocusedTrackOnly = false;
        else if (result == 21) safe->exportFocusedTrackOnly = true;
        else if (result == 30) safe->exportMatchLoopPhase = false;
        else if (result == 31) safe->exportMatchLoopPhase = true;
        if (safe->rootCanvas && safe->rootCanvas->dragMidi)
            safe->rootCanvas->dragMidi->repaint();
    });
}

void SliderRhythmMidiEditor::showSettingsMenu() {
    const auto snap = processor.snapshot();
    const auto curMatch = snap->sequence.inputChannelMatch;

    juce::PopupMenu menu;
    menu.addSectionHeader ("MIDI Input Channel Match");
    menu.addItem (20, "Auto (Exact Ch + CH 1 Fallback)", true, curMatch == sliderseq::InputChannelMatch::autoLiveCh1);
    menu.addItem (21, "Omni (Match Any Channel by Note)", true, curMatch == sliderseq::InputChannelMatch::omni);
    menu.addItem (22, "Strict (Require Exact Channel + Note)", true, curMatch == sliderseq::InputChannelMatch::strict);
    menu.addSeparator();
    menu.addSectionHeader ("Scroll Wheel & Trackpad");
    menu.addItem (1, "Vertical Wheel Adjusts Knobs & Faders (Else Scrolls View)", true, uiPrefs.verticalWheelControls);
    menu.addItem (2, "Horizontal Wheel Adjusts Knobs & Faders", true, uiPrefs.horizontalWheelControls);

    menu.setLookAndFeel (&mainLnf);
    juce::Component::SafePointer<SliderRhythmMidiEditor> safe (this);
    menu.showMenuAsync (juce::PopupMenu::Options().withTargetComponent (&rootCanvas->settingsBtn),
                        [safe] (int result) {
        if (safe == nullptr || result == 0) return;
        bool ok = true;
        if (result == 1) {
            safe->uiPrefs = safe->sharedState->updatePrefs ([] (auto& s) { s.verticalWheelControls = ! s.verticalWheelControls; }, &ok);
        } else if (result == 2) {
            safe->uiPrefs = safe->sharedState->updatePrefs ([] (auto& s) { s.horizontalWheelControls = ! s.horizontalWheelControls; }, &ok);
        } else if (result >= 20 && result <= 22) {
            const auto mode = sliderseq::clampInputChannelMatch (result - 20);
            safe->processor.setInputChannelMatch (mode);
            safe->uiPrefs = safe->sharedState->updatePrefs ([mode] (auto& s) { s.inputChannelMatch = mode; }, &ok);
            safe->scheduleAsyncRefresh();
        }
        if (! ok) return;
        safe->lastSeenPrefsGen = safe->sharedState->prefsGeneration.load (std::memory_order_acquire);
        safe->lastSeenDiskStamp = uiprefs::diskRevisionStamp();
        safe->applyThemeAndScale (false);
    });
}

void SliderRhythmMidiEditor::toggleMidiMapOverlay() {
    if (midiMapPanel != nullptr) {
        rootCanvas->removeChildComponent (midiMapPanel.get());
        midiMapPanel.reset();
        return;
    }
    midiMapPanel = std::make_unique<sliderui::MidiMapPanel> (processor, mainLnf);
    midiMapPanel->onClose = [this] {
        juce::Component::SafePointer<SliderRhythmMidiEditor> safe (this);
        juce::MessageManager::callAsync ([safe] {
            if (safe != nullptr && safe->midiMapPanel != nullptr)
                safe->toggleMidiMapOverlay();
        });
    };
    midiMapPanel->onChanged = [this] { scheduleAsyncRefresh(); };
    rootCanvas->addAndMakeVisible (*midiMapPanel);
    sliderui::disableKeyboardFocusTree (*midiMapPanel);
    midiMapPanel->refreshFromProcessor();
    resized();
}

void SliderRhythmMidiEditor::refreshHeaderStatusText (bool allThru) {
    if (! rootCanvas) return;
    const auto& p = mainLnf.currentPalette();
    const int64_t nowMs = juce::Time::currentTimeMillis();
    if (transientNotice.isNotEmpty() && nowMs < transientNoticeUntilMs) {
        rootCanvas->setOverlayAlert (true, transientNotice, false);
        return;
    }

    const bool noteOn = processor.isNoteLearnEnabled();
    const int armedTarget = processor.getLearnTarget();
    const bool armed = armedTarget >= 0;
    if (choosingLearnTarget || armed) {
        const juce::String learnedControl = armed
            ? sliderui::kControlNames[static_cast<size_t> (armedTarget % SliderRhythmMidiProcessor::controlCount)] : "";
        const auto ctrlEnum = armed ? static_cast<SliderRhythmMidiProcessor::Control> (armedTarget % SliderRhythmMidiProcessor::controlCount)
                                    : SliderRhythmMidiProcessor::slot;
        const juce::String learnHint = (noteOn && SliderRhythmMidiProcessor::supportsNoteLearnControl (ctrlEnum))
            ? "move CC/Note" : "move CC";
        const juce::String alertTxt = choosingLearnTarget
            ? "CLICK ANY CONTROL TO LEARN"
            : ("LEARN T" + juce::String (armedTarget / SliderRhythmMidiProcessor::controlCount + 1)
               + " " + learnedControl + ": " + learnHint);
        rootCanvas->setOverlayAlert (true, alertTxt, true);
        return;
    }

    rootCanvas->setOverlayAlert (false, {}, false);

    const juce::String transport = processor.isHostRecording() ? "REC"
                                 : processor.isHostPlaying() ? "PLAY"
                                 : processor.hasHostPosition() ? "STOP" : "IDLE";
    const auto midDot = juce::String::fromUTF8 (" \xc2\xb7 ");
    const int bpmInt = static_cast<int> (std::lround (processor.getLastKnownBpm()));
    const bool hasPos = processor.hasHostPosition();

    juce::StringArray candidates;
    if (allThru) {
        candidates.add ("BYPASS (ALL MIDI THRU)");
        candidates.add ("BYPASS" + midDot + "THRU");
        candidates.add ("BYPASS");
    } else if (hasPos) {
        const juce::String outStr = "OUT " + juce::String (processor.generatedNoteCount());
        candidates.add (transport + midDot + juce::String (bpmInt) + " BPM" + midDot + outStr);
        candidates.add (transport + midDot + juce::String (bpmInt) + " BPM");
        candidates.add (transport + midDot + juce::String (bpmInt));
        candidates.add (transport);
    } else {
        candidates.add (transport + midDot + "OUT " + juce::String (processor.generatedNoteCount()));
        candidates.add (transport);
    }

    const auto nextLamp = allThru ? p.soloCyan
                        : processor.isHostRecording() ? p.muteRed
                        : processor.isHostPlaying() ? p.orange : p.mutedInk;
    const juce::String primaryText = candidates[0];
    if (rootCanvas->statusLamp != nextLamp || rootCanvas->statusText != primaryText || rootCanvas->statusCandidates != candidates) {
        rootCanvas->statusLamp = nextLamp;
        rootCanvas->statusText = primaryText;
        rootCanvas->statusCandidates = std::move (candidates);
        const auto hl = RootCanvas::computeHeaderLayout (rootCanvas->getWidth());
        rootCanvas->repaint (hl.div2X, 0, std::max (60, rootCanvas->getWidth() - hl.div2X - hl.rightClusterW), 36);
    }
}

void SliderRhythmMidiEditor::refreshHeaderState (const SliderRhythmMidiProcessor::Snapshot& state) {
    if (! rootCanvas) return;
    const auto& p = mainLnf.currentPalette();
    rootCanvas->addTrack.setEnabled (state.sequence.trackCount < sliderseq::maxTracks);

    const bool dirty = ! mappingpresets::matchesState (state.activeMappingPreset, state.sequence);
    const juce::String presetLabel = juce::String (state.activeMappingPreset.name) + (dirty ? " *" : "");
    rootCanvas->presetNameBtn.setButtonText (presetLabel);
    rootCanvas->presetNameBtn.setColour (juce::TextButton::textColourOffId, dirty ? p.accentInk : p.ink);
    rootCanvas->presetSaveBtn.setColour (juce::TextButton::buttonColourId, dirty ? p.orangeTint : juce::Colours::transparentBlack);
    rootCanvas->presetSaveBtn.setColour (juce::TextButton::textColourOffId, dirty ? p.accentInk : p.mutedInk);

    const bool canU = processor.canUndo();
    const bool canR = processor.canRedo();
    rootCanvas->undoBtn.setEnabled (canU);
    rootCanvas->redoBtn.setEnabled (canR);
    rootCanvas->undoBtn.setTooltip (canU ? ("Undo: " + juce::String (processor.undoDescription())) : "Nothing to undo");
    rootCanvas->redoBtn.setTooltip (canR ? ("Redo: " + juce::String (processor.redoDescription())) : "Nothing to redo");
    rootCanvas->undoBtn.setColour (juce::TextButton::textColourOffId, canU ? p.ink : p.mutedInk);
    rootCanvas->redoBtn.setColour (juce::TextButton::textColourOffId, canR ? p.ink : p.mutedInk);

    rootCanvas->globalSwingValue = state.sequence.globalSwing;
    rootCanvas->globalSwingGrid = state.sequence.swingGrid;
    rootCanvas->globalSwingDial.setValue (state.sequence.globalSwing, juce::dontSendNotification);
    rootCanvas->globalSwingDial.getProperties().set ("midiBound",
        state.bindings[0][SliderRhythmMidiProcessor::globalSwing].cc >= 0);
    const bool is8thSwing = (state.sequence.swingGrid == sliderseq::SwingGrid::eighth);
    rootCanvas->swingGridBtn.setButtonText (is8thSwing ? "8TH" : "16TH");
    rootCanvas->swingGridBtn.setColour (juce::TextButton::buttonColourId,
                                        is8thSwing ? p.cyanTint : juce::Colours::transparentBlack);
    rootCanvas->swingGridBtn.setColour (juce::TextButton::textColourOffId,
                                        is8thSwing ? p.cyan : p.ink);
    rootCanvas->globalSwingScope.setSwing (state.sequence.globalSwing, state.sequence.swingGrid, p, mainLnf.getUiScale());

    bool anyMuted = false, anySolo = false;
    int totalBindings = 0;
    for (int i = 0; i < state.sequence.trackCount; ++i) {
        anyMuted = anyMuted || state.sequence.tracks[static_cast<size_t> (i)].muted;
        anySolo = anySolo || state.sequence.tracks[static_cast<size_t> (i)].solo;
        for (int c = 0; c < SliderRhythmMidiProcessor::controlCount; ++c)
            if (state.bindings[static_cast<size_t> (i)][static_cast<size_t> (c)].cc >= 0) ++totalBindings;
    }

    rootCanvas->unmuteAll.setEnabled (anyMuted);
    rootCanvas->unmuteAll.getProperties().set ("statusLed", static_cast<int64_t> (anyMuted ? p.muteRed.getARGB() : 0));
    rootCanvas->unmuteAll.setColour (juce::TextButton::buttonColourId, juce::Colours::transparentBlack);
    rootCanvas->unmuteAll.setColour (juce::TextButton::textColourOffId, anyMuted ? p.ink : p.mutedInk);

    rootCanvas->unsoloAll.setEnabled (anySolo);
    rootCanvas->unsoloAll.getProperties().set ("statusLed", static_cast<int64_t> (anySolo ? p.soloCyan.getARGB() : 0));
    rootCanvas->unsoloAll.setColour (juce::TextButton::buttonColourId, juce::Colours::transparentBlack);
    rootCanvas->unsoloAll.setColour (juce::TextButton::textColourOffId, anySolo ? p.ink : p.mutedInk);

    const int armedTarget = processor.getLearnTarget();
    const bool armed = armedTarget >= 0;
    const bool learnActive = choosingLearnTarget || armed;
    rootCanvas->learnBtn.setButtonText (learnActive ? "CANCEL" : "LEARN");
    rootCanvas->learnBtn.getProperties().set ("statusLed", static_cast<int64_t> (learnActive ? p.onAccent.getARGB() : 0));
    rootCanvas->learnBtn.setColour (juce::TextButton::buttonColourId, learnActive ? p.orange : juce::Colours::transparentBlack);
    rootCanvas->learnBtn.setColour (juce::TextButton::textColourOffId, learnActive ? p.onAccent : p.ink);

    rootCanvas->midiMapBtn.setButtonText (totalBindings > 0 ? ("MIDI MAP " + juce::String (totalBindings)) : "MIDI MAP");
    rootCanvas->midiMapBtn.getProperties().set ("statusLed", static_cast<int64_t> (totalBindings > 0 ? p.cyan.getARGB() : 0));
    rootCanvas->midiMapBtn.setColour (juce::TextButton::textColourOffId, totalBindings > 0 ? p.ink : p.mutedInk);

    const bool unmappedMuted = (state.sequence.unmappedMode == sliderseq::UnmappedRouteMode::block);
    rootCanvas->unmappedModeBtn.setButtonText (unmappedMuted ? "OTHER: MUTE" : "OTHER: THRU");
    rootCanvas->unmappedModeBtn.getProperties().set ("statusLed", static_cast<int64_t> (unmappedMuted ? p.orange.getARGB() : 0));
    rootCanvas->unmappedModeBtn.setColour (juce::TextButton::buttonColourId, unmappedMuted ? p.orangeTint : juce::Colours::transparentBlack);
    rootCanvas->unmappedModeBtn.setColour (juce::TextButton::textColourOffId, unmappedMuted ? p.accentInk : p.mutedInk);

    const bool allThru = (state.playbackMode == sliderseq::PlaybackMode::thru);
    cachedAllThru = allThru;
    refreshHeaderStatusText (allThru);

    rootCanvas->playbackMode.setButtonText ("BYPASS");
    rootCanvas->playbackMode.getProperties().set ("statusLed", static_cast<int64_t> (allThru ? p.soloCyan.getARGB() : 0));
    rootCanvas->playbackMode.setColour (juce::TextButton::buttonColourId, allThru ? p.cyanTint : juce::Colours::transparentBlack);
    rootCanvas->playbackMode.setColour (juce::TextButton::textColourOffId, allThru ? p.cyan : p.mutedInk);

    rootCanvas->repaint();
}

void SliderRhythmMidiEditor::timerCallback() {
    const uint64_t prefGen = sharedState->prefsGeneration.load (std::memory_order_acquire);
    bool prefsDirty = (prefGen != lastSeenPrefsGen);
    if (! prefsDirty && (++diskCheckDivider >= 15)) {
        diskCheckDivider = 0;
        const uint64_t stamp = uiprefs::diskRevisionStamp();
        if (stamp != lastSeenDiskStamp) {
            lastSeenDiskStamp = stamp;
            const auto diskPrefs = sharedState->reloadFromDisk();
            if (diskPrefs.darkMode != uiPrefs.darkMode || diskPrefs.scalePercent != uiPrefs.scalePercent
                || diskPrefs.verticalWheelControls != uiPrefs.verticalWheelControls
                || diskPrefs.horizontalWheelControls != uiPrefs.horizontalWheelControls) {
                prefsDirty = true;
            }
        }
    }
    if (prefsDirty) {
        const auto updated = sharedState->currentPrefs();
        const bool scaleChanged = updated.scalePercent != uiPrefs.scalePercent;
        uiPrefs = updated;
        lastSeenPrefsGen = sharedState->prefsGeneration.load (std::memory_order_acquire);
        lastSeenDiskStamp = uiprefs::diskRevisionStamp();
        applyThemeAndScale (scaleChanged);
    }

    const uint64_t currentVersion = processor.stateVersion();
    const bool hostOrAudioDirty = processor.hasPendingHostOrAudioChanges();
    if (currentVersion != lastSeenVersion || hostOrAudioDirty) {
        processor.syncAudioCcToApvts();
        const auto state = processor.snapshot();
        if (shownTrackCount != state->sequence.trackCount) {
            syncStripCount (*state);
        } else {
            for (size_t i = 0; i < strips.size(); ++i)
                strips[i]->refresh (*state, static_cast<int> (i) == focusedTrackIndex);
            lastSeenVersion = state->snapshotVersion;
        }
        if (midiMapPanel)
            midiMapPanel->refreshFromProcessor();
        if (activeMacroEditorPtr != nullptr)
            activeMacroEditorPtr->syncFromProcessor (false);
        if (activeSlotMapPtr != nullptr)
            activeSlotMapPtr->syncFromProcessor (false);
        refreshHeaderState (*state);
    } else {
        for (auto& strip : strips) strip->updatePlayhead();
        refreshHeaderStatusText (cachedAllThru);
    }
}

void SliderRhythmMidiEditor::paint (juce::Graphics& g) {
    g.fillAll (mainLnf.currentPalette().chassis);
}

void SliderRhythmMidiEditor::resized() {
    if (! rootCanvas) return;
    const float requestedScale = static_cast<float> (uiPrefs.scalePercent) / 100.0f;
    float effectiveScale = requestedScale;
    if (getWidth() > 0)
        effectiveScale = std::min (effectiveScale, std::max (0.5f, static_cast<float> (getWidth()) / static_cast<float> (kMinLogicalW)));
    if (getHeight() > 0)
        effectiveScale = std::min (effectiveScale, std::max (0.5f, static_cast<float> (getHeight()) / static_cast<float> (kMinLogicalH)));

    mainLnf.setUiScale (effectiveScale);
    faderLnf.setUiScale (effectiveScale);
    rootCanvas->setTransform (juce::AffineTransform::scale (effectiveScale));

    const int logicalW = std::max (kMinLogicalW, static_cast<int> (std::floor (static_cast<float> (getWidth()) / effectiveScale)));
    const int gripHeight = resizableCorner != nullptr ? std::max (kGripReserveH, resizableCorner->getHeight()) : kGripReserveH;
    const int maxLogicalHBeforeGrip = static_cast<int> (std::floor (static_cast<float> (std::max (0, getHeight() - gripHeight)) / effectiveScale));
    const int logicalH = std::max (360, maxLogicalHBeforeGrip);
    rootCanvas->setBounds (0, 0, logicalW, logicalH);

    const int stageH = std::max (200, logicalH - kHeaderHeight);
    const int vpW = std::max (200, logicalW - 2);
    viewport.setBounds (1, kHeaderHeight, vpW, stageH);

    const int trackCount = std::max (1, static_cast<int> (strips.size()));
    const int stripW = (trackCount <= 4 && vpW >= trackCount * kMinPerformStripW)
        ? std::min (kMaxFourTrackStripW, vpW / trackCount)
        : kDefaultPerformStripW;
    const int totalContentW = trackCount * stripW;
    const bool needsHBar = totalContentW > vpW;
    const int availStripH = std::max (180, stageH - (needsHBar ? kScrollBarH : 0));
    const int stripH = std::max (std::min (kMinStripH, availStripH), availStripH);

    stripContent.setSize (totalContentW, stripH);
    for (int i = 0; i < static_cast<int> (strips.size()); ++i)
        strips[static_cast<size_t> (i)]->setBounds (i * stripW, 0, stripW, stripH);

    if (midiMapPanel) {
        const int mw = std::min (560, logicalW - 40);
        const int mh = std::min (380, logicalH - kHeaderHeight - 20);
        midiMapPanel->setBounds ((logicalW - mw) / 2, kHeaderHeight + 10, mw, mh);
        midiMapPanel->toFront (false);
    }
    if (activePopoverFrame != nullptr) {
        positionActivePopover();
        activePopoverFrame->toFront (false);
    }
}
