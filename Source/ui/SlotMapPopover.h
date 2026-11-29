#pragma once

#include "../ThemePalette.h"
#include "../PatternPresets.h"
#include "../PluginProcessor.h"
#include "../SequencerEngine.h"
#include "../TrackPresets.h"
#include "Controls.h"
#include <juce_gui_basics/juce_gui_basics.h>
#include <algorithm>
#include <array>
#include <functional>
#include <memory>
#include <optional>
#include <vector>

namespace sliderui {

// Non-modal, zero-keyboard-capture Fader Slot Map Editor Popover.
// Mirrors the physical vertical fader 1:1 from TOP down to 0:
//   - Top row: enable/disable TOP End-Zone (THRU / MUTE) + 1-click audition
//   - Middle rows: active slots ordered S<N> down to S01 (matching upward fader travel!)
//     with mini 16-bucket step preview, 1-level beat menu, vector chevrons (step beats),
//     vector up/down arrows (reorder along fader), CLR, and vector trash delete (reduces zones).
//   - Bottom row: enable/disable 0 End-Zone (MUTE / THRU) + 1-click audition
//   - Footer: + ADD SLOT (N/12) and Middle Zone SEQ / SEQ+IN toggle.
// Depends ONLY on ThemePalette.h + Controls.h.
class SlotMapPopover final : public juce::Component,
                             private juce::Timer {
public:
    static constexpr int kPopoverWidth = 488;
    static constexpr int kHeaderH = 34;
    static constexpr int kEndZoneRowH = 28;
    static constexpr int kRowH = 26;
    static constexpr int kFooterH = 32;

    std::function<void()> onRequestClose;
    std::function<void()> onSlotsChanged;
    std::function<void()> onPreferredSizeChanged;
    std::function<void(const sliderseq::Pattern&)> onCopyPattern;
    std::function<std::optional<sliderseq::Pattern>()> onGetClipboard;

    SlotMapPopover (SliderRhythmMidiProcessor& procIn,
                    slidertheme::ThemeLookAndFeel& lnfIn,
                    int trackIdxIn,
                    const std::vector<trackpresets::Bank>& factoryBanksIn)
        : processor (procIn), lnf (lnfIn), trackIdx (trackIdxIn), factoryBanks (factoryBanksIn),
          closeBtn (glyphs::Kind::closeCross, "Close Slot Map") {
        setOpaque (true);
        setLookAndFeel (&lnf);
        setWantsKeyboardFocus (false);
        setMouseClickGrabsKeyboardFocus (false);

        bankBtn.setButtonText ("LOAD BANK");
        bankBtn.getProperties().set ("style", "command");
        bankBtn.getProperties().set ("dropdown", true);
        bankBtn.setTooltip ("Load a full 12-slot Track Bank preset onto this track (Undoable)");
        bankBtn.onClick = [this] { showTrackBankMenu(); };
        addAndMakeVisible (bankBtn);

        closeBtn.setTooltip ("Close Slot Map Editor");
        closeBtn.onClick = [this] { if (onRequestClose) onRequestClose(); };
        addAndMakeVisible (closeBtn);

        // Top End-Zone row controls
        topRow = std::make_unique<EndZoneRow> (lnf, true);
        topRow->onAudition = [this] { auditionTopZone(); };
        topRow->onToggleEnabled = [this] { toggleTopEnabled(); };
        topRow->onSelectMode = [this] (sliderseq::EndZoneMode m) { setTopMode (m); };
        addAndMakeVisible (*topRow);

        // Bottom 0 End-Zone row controls
        botRow = std::make_unique<EndZoneRow> (lnf, false);
        botRow->onAudition = [this] { auditionBottomZone(); };
        botRow->onToggleEnabled = [this] { toggleBottomEnabled(); };
        botRow->onSelectMode = [this] (sliderseq::EndZoneMode m) { setBottomMode (m); };
        addAndMakeVisible (*botRow);

        // Pattern slot rows (indexed 0..11 for S01..S12; positioned top-to-bottom S<N>..S01!)
        for (int s = 0; s < sliderseq::slotsPerTrack; ++s) {
            auto row = std::make_unique<SlotRow> (lnf, s);
            row->onSelectSlot = [this, s] { auditionSlot (s); };
            row->onPickBeat = [this, s] { showFlatBeatMenuForSlot (s); };
            row->onStepBeat = [this, s] (int delta) { stepBeatForSlot (s, delta); };
            // Moving UP visually moves toward higher fader slot (s + 1); moving DOWN moves toward S01 (s - 1).
            row->onMoveUp = [this, s] { swapSlotWith (s, s + 1); };
            row->onMoveDown = [this, s] { swapSlotWith (s, s - 1); };
            row->onClearSlot = [this, s] { clearSlot (s); };
            row->onDeleteSlot = [this, s] { deleteSlot (s); };
            addChildComponent (*row);
            rows[static_cast<size_t> (s)] = std::move (row);
        }

        // Footer: + ADD SLOT & Middle Zone SEQ / SEQ+IN
        addSlotBtn.getProperties().set ("style", "command");
        addSlotBtn.setTooltip ("Add a pattern slot to the top of this track's fader (up to 12 slots, Undoable)");
        addSlotBtn.onClick = [this] { addSlot(); };
        addAndMakeVisible (addSlotBtn);

        midSeqBtn.setButtonText ("SEQ");
        midSeqBtn.getProperties().set ("style", "segment");
        midSeqBtn.setTooltip ("Middle slots play Sequencer rhythm only (replaces incoming MIDI for this track)");
        midSeqBtn.onClick = [this] { setMidMode (sliderseq::MidRouteMode::gen); };
        addAndMakeVisible (midSeqBtn);

        midMixBtn.setButtonText ("SEQ+IN");
        midMixBtn.getProperties().set ("style", "segment");
        midMixBtn.setTooltip ("Middle slots layer Sequencer rhythm + live incoming MIDI for this track");
        midMixBtn.onClick = [this] { setMidMode (sliderseq::MidRouteMode::genPlusThru); };
        addAndMakeVisible (midMixBtn);

        disableKeyboardFocusTree (*this);
        syncFromProcessor (true);
        startTimerHz (20);
    }

    ~SlotMapPopover() override {
        stopTimer();
        detachFromHost();
    }

    bool keyPressed (const juce::KeyPress&) override { return false; }
    bool keyStateChanged (bool) override { return false; }

    void detachFromHost() noexcept {
        detached = true;
        stopTimer();
        onRequestClose = nullptr;
        onSlotsChanged = nullptr;
        onPreferredSizeChanged = nullptr;
        onCopyPattern = nullptr;
        onGetClipboard = nullptr;
        setLookAndFeel (nullptr);
    }

    int getTrackIndex() const noexcept { return trackIdx; }

    static int findMatchingBankIndex (const juce::String& trackName, int fallbackTrackIdx,
                                      const std::vector<trackpresets::Bank>& banks) noexcept {
        if (banks.empty()) return -1;
        const auto upName = trackName.trim().toUpperCase();
        for (size_t i = 0; i < banks.size(); ++i) {
            const auto bName = juce::String (banks[i].name).trim().toUpperCase();
            if (upName == bName || upName.contains (bName) || bName.contains (upName))
                return static_cast<int> (i);
        }
        return std::clamp (fallbackTrackIdx, 0, static_cast<int> (banks.size()) - 1);
    }

    int preferredHeight() const noexcept {
        const int z = std::clamp (cachedActiveZones, 1, sliderseq::slotsPerTrack);
        return kHeaderH + kEndZoneRowH + z * kRowH + kEndZoneRowH + kFooterH + 16;
    }

    void refreshTheme() {
        if (detached) return;
        syncFromProcessor (true);
    }

    void syncFromProcessor (bool force = false) {
        if (detached) return;
        const auto ver = processor.stateVersion();
        const auto snap = processor.snapshot();
        if (trackIdx < 0 || trackIdx >= snap->sequence.trackCount) return;
        const auto& tr = snap->sequence.tracks[static_cast<size_t> (trackIdx)];
        if (! force && ver == lastSeenVersion && cachedActiveZones == tr.activeZones
            && cachedSlot == tr.slot && cachedTrackName == tr.name)
            return;

        lastSeenVersion = ver;
        const bool zonesChanged = (cachedActiveZones != tr.activeZones);
        cachedTrack = tr;
        cachedTrackName = tr.name;
        cachedActiveZones = std::clamp (tr.activeZones, 1, sliderseq::slotsPerTrack);
        cachedSlot = tr.slot;
        cachedEditSlot = sliderseq::resolveEditingPatternIndex (tr);

        if (tr.topMode != sliderseq::EndZoneMode::off)
            lastTopEnabledMode = tr.topMode;
        if (tr.bottomMode != sliderseq::EndZoneMode::off)
            lastBotEnabledMode = tr.bottomMode;

        const auto& p = lnf.currentPalette();
        closeBtn.setColour (juce::TextButton::textColourOffId, p.mutedInk);
        bankBtn.setColour (juce::TextButton::textColourOffId, p.ink);

        const bool inTop = sliderseq::isTrackInTopZone (tr.slot, tr.activeZones, tr.topMode);
        const bool inBot = sliderseq::isTrackInBottomZone (tr.slot, tr.bottomMode);
        const bool inGen = ! inTop && ! inBot;

        topRow->sync (tr.topMode, lastTopEnabledMode, inTop);
        botRow->sync (tr.bottomMode, lastBotEnabledMode, inBot);

        const bool canDelete = (cachedActiveZones > 1);
        for (int s = 0; s < sliderseq::slotsPerTrack; ++s) {
            auto& row = *rows[static_cast<size_t> (s)];
            const bool vis = (s < cachedActiveZones);
            row.setVisible (vis);
            if (vis) {
                const bool isLive = inGen && (tr.slot - 1 == s);
                const bool isEdit = ! inGen && (cachedEditSlot == s);
                const bool canUp = (s + 1 < cachedActiveZones); // toward higher slot / TOP
                const bool canDn = (s > 0);                     // toward lower slot / 0
                row.sync (tr.patterns[static_cast<size_t> (s)], isLive, isEdit, canUp, canDn, canDelete);
            }
        }

        addSlotBtn.setEnabled (cachedActiveZones < sliderseq::slotsPerTrack);
        addSlotBtn.setButtonText ("+ ADD SLOT (" + juce::String (cachedActiveZones) + "/12)");
        addSlotBtn.setColour (juce::TextButton::textColourOffId,
                              cachedActiveZones < sliderseq::slotsPerTrack ? p.ink : p.mutedInk);

        const bool isSeqOnly = (tr.midMode == sliderseq::MidRouteMode::gen);
        midSeqBtn.getProperties().set ("segmentActive", isSeqOnly);
        midSeqBtn.setColour (juce::TextButton::textColourOffId, isSeqOnly ? p.ink : p.mutedInk);
        midMixBtn.getProperties().set ("segmentActive", ! isSeqOnly);
        midMixBtn.setColour (juce::TextButton::buttonColourId, ! isSeqOnly ? p.cyanTint : juce::Colours::transparentBlack);
        midMixBtn.setColour (juce::TextButton::textColourOffId, ! isSeqOnly ? p.cyan : p.mutedInk);

        if (zonesChanged || getHeight() != preferredHeight() || getWidth() != kPopoverWidth) {
            setSize (kPopoverWidth, preferredHeight());
            if (onPreferredSizeChanged) onPreferredSizeChanged();
        }
        resized();
        repaint();
    }

    void resized() override {
        const int w = getWidth();
        const int pad = 8;

        closeBtn.setBounds (w - pad - 24, 5, 24, 24);
        bankBtn.setBounds (closeBtn.getX() - 102, 5, 96, 24);

        int y = kHeaderH + 4;
        topRow->setBounds (pad, y, w - pad * 2, kEndZoneRowH - 2);
        y += kEndZoneRowH + 2;

        // Top-to-bottom matches the vertical fader: S<activeZones> at top down to S01 at bottom!
        for (int visualRow = 0; visualRow < cachedActiveZones && visualRow < sliderseq::slotsPerTrack; ++visualRow) {
            const int s = cachedActiveZones - 1 - visualRow;
            rows[static_cast<size_t> (s)]->setBounds (pad, y + visualRow * kRowH, w - pad * 2, kRowH - 2);
        }
        y += cachedActiveZones * kRowH + 2;

        botRow->setBounds (pad, y, w - pad * 2, kEndZoneRowH - 2);

        const int fy = getHeight() - kFooterH + 4;
        addSlotBtn.setBounds (pad, fy, 134, 24);
        midMixBtn.setBounds (w - pad - 60, fy, 60, 24);
        midSeqBtn.setBounds (midMixBtn.getX() - 48, fy, 46, 24);
    }

    void paint (juce::Graphics& g) override {
        const auto& p = lnf.currentPalette();
        const auto b = getLocalBounds().toFloat();

        g.setColour (p.chassis);
        g.fillRect (b);
        g.setColour (p.panelWell);
        g.fillRect (0, 0, getWidth(), kHeaderH);
        g.setColour (p.hairline);
        g.drawHorizontalLine (kHeaderH, 0.0f, b.getWidth());
        g.drawHorizontalLine (kHeaderH + kEndZoneRowH + 4, 8.0f, b.getWidth() - 8.0f);
        g.drawHorizontalLine (getHeight() - kFooterH - kEndZoneRowH - 4, 8.0f, b.getWidth() - 8.0f);
        g.drawHorizontalLine (getHeight() - kFooterH, 0.0f, b.getWidth());

        g.setFont (lnf.fontControl());
        g.setColour (p.orange);
        g.drawText (juce::String (trackIdx + 1).paddedLeft ('0', 2), 10, 0, 22, kHeaderH, juce::Justification::centredLeft, false);
        g.setColour (p.ink);
        g.drawFittedText (juce::String (cachedTrackName) + "  SLOT MAP", 32, 0, getWidth() - 150, kHeaderH,
                          juce::Justification::centredLeft, 1, 0.90f);

        // Footer middle-zone label
        const int fy = getHeight() - kFooterH;
        g.setFont (lnf.fontMicro());
        g.setColour (p.mutedInk);
        g.drawText ("MIDDLE SLOTS", midSeqBtn.getX() - 96, fy, 92, kFooterH, juce::Justification::centredRight, false);

        g.setColour (p.controlBorder);
        g.drawRect (b.reduced (0.5f), 1.2f);
    }

private:
    struct EndZoneRow final : public juce::Component {
        std::function<void()> onAudition;
        std::function<void()> onToggleEnabled;
        std::function<void(sliderseq::EndZoneMode)> onSelectMode;

        EndZoneRow (slidertheme::ThemeLookAndFeel& lnfIn, bool isTopIn)
            : lnf (lnfIn), isTop (isTopIn) {
            setWantsKeyboardFocus (false);
            setMouseClickGrabsKeyboardFocus (false);

            tagBtn.setButtonText (isTop ? "T" : "0");
            tagBtn.getProperties().set ("style", "command");
            tagBtn.setTooltip (isTop ? "Move fader to TOP end-zone" : "Move fader to 0 bottom end-zone");
            tagBtn.onClick = [this] { if (onAudition) onAudition(); };
            addAndMakeVisible (tagBtn);

            enableBtn.getProperties().set ("style", "command");
            enableBtn.setTooltip (isTop ? "Enable or disable the TOP fader detent" : "Enable or disable the 0 bottom fader detent");
            enableBtn.onClick = [this] { if (onToggleEnabled) onToggleEnabled(); };
            addAndMakeVisible (enableBtn);

            modeABtn.setButtonText (isTop ? "THRU" : "MUTE");
            modeABtn.getProperties().set ("style", "segment");
            modeABtn.setTooltip (isTop ? "Pass live MIDI through when fader is at TOP"
                                       : "Silence and block this track when fader is at 0");
            modeABtn.onClick = [this] {
                if (onSelectMode) onSelectMode (isTop ? sliderseq::EndZoneMode::thru : sliderseq::EndZoneMode::block);
            };
            addAndMakeVisible (modeABtn);

            modeBBtn.setButtonText (isTop ? "MUTE" : "THRU");
            modeBBtn.getProperties().set ("style", "segment");
            modeBBtn.setTooltip (isTop ? "Silence and block this track when fader is at TOP"
                                       : "Pass live MIDI through when fader is at 0");
            modeBBtn.onClick = [this] {
                if (onSelectMode) onSelectMode (isTop ? sliderseq::EndZoneMode::block : sliderseq::EndZoneMode::thru);
            };
            addAndMakeVisible (modeBBtn);

            disableKeyboardFocusTree (*this);
        }

        void sync (sliderseq::EndZoneMode curMode, sliderseq::EndZoneMode rememberedMode, bool isLiveIn) {
            enabled = (curMode != sliderseq::EndZoneMode::off);
            mode = enabled ? curMode : rememberedMode;
            isLive = isLiveIn && enabled;
            const auto& p = lnf.currentPalette();
            const bool isThru = (mode == sliderseq::EndZoneMode::thru);

            tagBtn.setEnabled (enabled);
            tagBtn.setColour (juce::TextButton::buttonColourId,
                              isLive ? (isThru ? p.cyan : p.orange) : juce::Colours::transparentBlack);
            tagBtn.setColour (juce::TextButton::textColourOffId,
                              isLive ? p.onAccent : (enabled ? (isThru ? p.cyan : p.accentInk) : p.mutedInk));

            enableBtn.setButtonText (enabled ? "ON" : "OFF");
            enableBtn.setColour (juce::TextButton::buttonColourId,
                                 enabled ? (isThru ? p.cyanTint : p.orangeTint) : juce::Colours::transparentBlack);
            enableBtn.setColour (juce::TextButton::textColourOffId,
                                 enabled ? (isThru ? p.cyan : p.accentInk) : p.mutedInk);
            enableBtn.getProperties().set ("statusLed", static_cast<int64_t> (
                enabled ? (isThru ? p.cyan : p.orange).getARGB() : 0));

            const auto modeA = isTop ? sliderseq::EndZoneMode::thru : sliderseq::EndZoneMode::block;
            const bool aActive = enabled && (curMode == modeA);
            const bool bActive = enabled && ! aActive;
            modeABtn.getProperties().set ("segmentActive", aActive);
            modeBBtn.getProperties().set ("segmentActive", bActive);
            modeABtn.setColour (juce::TextButton::textColourOffId,
                                aActive ? (isTop ? p.cyan : p.accentInk) : p.mutedInk);
            modeBBtn.setColour (juce::TextButton::textColourOffId,
                                bActive ? (isTop ? p.accentInk : p.cyan) : p.mutedInk);
            repaint();
        }

        void resized() override {
            const int y = 2;
            const int ch = getHeight() - 4;
            tagBtn.setBounds (2, y, 34, ch);
            enableBtn.setBounds (42, y, 48, ch);
            modeBBtn.setBounds (getWidth() - 56, y, 54, ch);
            modeABtn.setBounds (modeBBtn.getX() - 56, y, 54, ch);
        }

        void paint (juce::Graphics& g) override {
            const auto& p = lnf.currentPalette();
            const auto b = getLocalBounds().toFloat();
            const bool isThru = (mode == sliderseq::EndZoneMode::thru);
            const auto bg = isLive ? (isThru ? p.cyanTint.withAlpha (0.50f) : p.orangeTint.withAlpha (0.45f))
                                   : p.panelWell.withAlpha (enabled ? 0.65f : 0.30f);
            g.setColour (bg);
            g.fillRoundedRectangle (b, 2.0f);

            g.setFont (lnf.fontControl());
            g.setColour (enabled ? p.ink : p.mutedInk);
            const juce::String label = isTop ? "TOP END-ZONE (ABOVE SLOTS)" : "BOTTOM 0 ZONE (FLOOR)";
            g.drawText (label, 98, 0, std::max (60, modeABtn.getX() - 104), getHeight(),
                        juce::Justification::centredLeft, true);
        }

        slidertheme::ThemeLookAndFeel& lnf;
        bool isTop = true;
        bool enabled = true;
        bool isLive = false;
        sliderseq::EndZoneMode mode = sliderseq::EndZoneMode::thru;
        ControlButton tagBtn, enableBtn, modeABtn, modeBBtn;
    };

    struct SlotRow final : public juce::Component {
        std::function<void()> onSelectSlot;
        std::function<void()> onPickBeat;
        std::function<void(int)> onStepBeat;
        std::function<void()> onMoveUp;
        std::function<void()> onMoveDown;
        std::function<void()> onClearSlot;
        std::function<void()> onDeleteSlot;

        SlotRow (slidertheme::ThemeLookAndFeel& lnfIn, int slotIdxIn)
            : lnf (lnfIn), slotIdx (slotIdxIn),
              prevBeatBtn (glyphs::Kind::chevronLeft, "Previous Beat"),
              nextBeatBtn (glyphs::Kind::chevronRight, "Next Beat"),
              upBtn (glyphs::Kind::arrowUp, "Move Slot Up"),
              dnBtn (glyphs::Kind::arrowDown, "Move Slot Down"),
              delBtn (glyphs::Kind::trash, "Delete Slot") {
            setWantsKeyboardFocus (false);
            setMouseClickGrabsKeyboardFocus (false);

            slotBtn.setButtonText ("S" + juce::String (slotIdx + 1).paddedLeft ('0', 2));
            slotBtn.getProperties().set ("style", "command");
            slotBtn.setTooltip ("Move fader to Slot " + juce::String (slotIdx + 1));
            slotBtn.onClick = [this] { if (onSelectSlot) onSelectSlot(); };
            addAndMakeVisible (slotBtn);

            nameBtn.getProperties().set ("style", "command");
            nameBtn.getProperties().set ("dropdown", true);
            nameBtn.getProperties().set ("alignLeft", true);
            nameBtn.setTooltip ("Choose a beat preset for Slot " + juce::String (slotIdx + 1));
            nameBtn.onClick = [this] { if (onPickBeat) onPickBeat(); };
            addAndMakeVisible (nameBtn);

            prevBeatBtn.setTooltip ("Previous beat in this track's bank");
            prevBeatBtn.onClick = [this] { if (onStepBeat) onStepBeat (-1); };
            addAndMakeVisible (prevBeatBtn);

            nextBeatBtn.setTooltip ("Next beat in this track's bank");
            nextBeatBtn.onClick = [this] { if (onStepBeat) onStepBeat (+1); };
            addAndMakeVisible (nextBeatBtn);

            upBtn.setTooltip ("Move slot higher on fader");
            upBtn.onClick = [this] { if (onMoveUp) onMoveUp(); };
            addAndMakeVisible (upBtn);

            dnBtn.setTooltip ("Move slot lower on fader");
            dnBtn.onClick = [this] { if (onMoveDown) onMoveDown(); };
            addAndMakeVisible (dnBtn);

            clrBtn.setButtonText ("CLR");
            clrBtn.getProperties().set ("style", "command");
            clrBtn.setTooltip ("Clear all steps in Slot " + juce::String (slotIdx + 1) + " (keeps slot)");
            clrBtn.onClick = [this] { if (onClearSlot) onClearSlot(); };
            addAndMakeVisible (clrBtn);

            delBtn.setTooltip ("Delete Slot " + juce::String (slotIdx + 1) + " and shorten fader zones (Undoable)");
            delBtn.onClick = [this] { if (onDeleteSlot) onDeleteSlot(); };
            addAndMakeVisible (delBtn);

            disableKeyboardFocusTree (*this);
        }

        void sync (const sliderseq::Pattern& pat, bool isLiveIn, bool isEditIn,
                   bool canUp, bool canDn, bool canDelete) {
            pattern = pat;
            isLive = isLiveIn;
            isEdit = isEditIn;
            const auto& p = lnf.currentPalette();

            bool hasAnyStep = false;
            const int len = std::clamp (pat.length, 1, std::clamp (pat.grid, 1, 64));
            for (int i = 0; i < len && i < 64; ++i)
                if (pat.steps[static_cast<size_t> (i)]) { hasAnyStep = true; break; }

            slotBtn.setColour (juce::TextButton::buttonColourId,
                               isLive ? p.orange : (isEdit ? p.orangeTint : juce::Colours::transparentBlack));
            slotBtn.setColour (juce::TextButton::textColourOffId,
                               isLive ? p.onAccent : (isEdit ? p.accentInk : p.mutedInk));
            nameBtn.setButtonText (hasAnyStep ? juce::String (pat.name) : "(Empty)");
            nameBtn.setColour (juce::TextButton::textColourOffId,
                               hasAnyStep ? (isLive ? p.ink : p.ink.withAlpha (0.88f)) : p.mutedInk);
            prevBeatBtn.setColour (juce::TextButton::textColourOffId, p.mutedInk);
            nextBeatBtn.setColour (juce::TextButton::textColourOffId, p.mutedInk);
            upBtn.setEnabled (canUp);
            dnBtn.setEnabled (canDn);
            upBtn.setColour (juce::TextButton::textColourOffId, p.mutedInk);
            dnBtn.setColour (juce::TextButton::textColourOffId, p.mutedInk);
            clrBtn.setColour (juce::TextButton::textColourOffId, p.mutedInk);
            delBtn.setEnabled (canDelete);
            delBtn.setColour (juce::TextButton::textColourOffId, p.mutedInk);
            repaint();
        }

        void resized() override {
            const int y = 1;
            const int ch = getHeight() - 2;
            slotBtn.setBounds (2, y, 34, ch);
            // Mini step density preview sits at x = 40 .. 116 (76px wide)
            const int rightPad = 2;
            delBtn.setBounds (getWidth() - rightPad - 22, y, 22, ch);
            clrBtn.setBounds (delBtn.getX() - 34, y, 32, ch);
            dnBtn.setBounds (clrBtn.getX() - 22, y, 20, ch);
            upBtn.setBounds (dnBtn.getX() - 22, y, 20, ch);
            nextBeatBtn.setBounds (upBtn.getX() - 22, y, 20, ch);
            prevBeatBtn.setBounds (nextBeatBtn.getX() - 22, y, 20, ch);
            nameBtn.setBounds (120, y, std::max (56, prevBeatBtn.getX() - 124), ch);
        }

        void paint (juce::Graphics& g) override {
            const auto& p = lnf.currentPalette();
            const auto b = getLocalBounds().toFloat();
            g.setColour (isLive ? p.orangeTint.withAlpha (0.45f) : p.panelWell.withAlpha (0.45f));
            g.fillRoundedRectangle (b, 2.0f);

            const juce::Rectangle<float> mini (40.0f, 4.0f, 76.0f, static_cast<float> (getHeight() - 8));
            g.setColour (p.scopeBg);
            g.fillRoundedRectangle (mini, 1.5f);
            g.setColour (p.hairline);
            g.drawRoundedRectangle (mini, 1.5f, 0.8f);

            const int len = std::clamp (pattern.length, 1, std::clamp (pattern.grid, 1, 64));
            const int cols = 16;
            const float cellW = (mini.getWidth() - 4.0f) / static_cast<float> (cols);
            for (int c = 0; c < cols; ++c) {
                const int s0 = (c * len) / cols;
                const int s1 = std::max (s0 + 1, ((c + 1) * len) / cols);
                bool hit = false;
                for (int s = s0; s < s1 && s < 64; ++s)
                    if (pattern.steps[static_cast<size_t> (s)]) { hit = true; break; }
                const float cx = mini.getX() + 2.0f + static_cast<float> (c) * cellW;
                if (hit) {
                    g.setColour (isLive ? p.orange : p.accentInk.withAlpha (0.85f));
                    g.fillRect (cx + 0.5f, mini.getY() + 3.0f, std::max (1.5f, cellW - 1.5f), mini.getHeight() - 6.0f);
                } else if (c % 4 == 0) {
                    g.setColour (p.scopeGrid);
                    g.fillRect (cx + 0.8f, mini.getBottom() - 4.0f, std::max (1.0f, cellW - 2.0f), 2.0f);
                }
            }
        }

        slidertheme::ThemeLookAndFeel& lnf;
        int slotIdx = 0;
        bool isLive = false;
        bool isEdit = false;
        sliderseq::Pattern pattern {};
        ControlButton slotBtn, nameBtn, clrBtn;
        GlyphButton prevBeatBtn, nextBeatBtn, upBtn, dnBtn, delBtn;
    };

    int matchingBankIndex() const noexcept {
        return std::max (0, findMatchingBankIndex (cachedTrackName, trackIdx, factoryBanks));
    }

    void auditionSlot (int slotIdx) {
        processor.setHostParamValue (trackIdx, "slot", static_cast<float> (slotIdx + 1), true);
        syncFromProcessor (true);
        if (onSlotsChanged) onSlotsChanged();
    }

    void auditionTopZone() {
        const auto snap = processor.snapshot();
        if (trackIdx < 0 || trackIdx >= snap->sequence.trackCount) return;
        const auto& tr = snap->sequence.tracks[static_cast<size_t> (trackIdx)];
        if (tr.topMode == sliderseq::EndZoneMode::off) return;
        processor.setHostParamValue (trackIdx, "slot", static_cast<float> (tr.activeZones + 1), true);
        syncFromProcessor (true);
        if (onSlotsChanged) onSlotsChanged();
    }

    void auditionBottomZone() {
        const auto snap = processor.snapshot();
        if (trackIdx < 0 || trackIdx >= snap->sequence.trackCount) return;
        const auto& tr = snap->sequence.tracks[static_cast<size_t> (trackIdx)];
        if (tr.bottomMode == sliderseq::EndZoneMode::off) return;
        processor.setHostParamValue (trackIdx, "slot", 0.0f, true);
        syncFromProcessor (true);
        if (onSlotsChanged) onSlotsChanged();
    }

    void toggleTopEnabled() {
        const auto snap = processor.snapshot();
        if (trackIdx < 0 || trackIdx >= snap->sequence.trackCount) return;
        const auto cur = snap->sequence.tracks[static_cast<size_t> (trackIdx)].topMode;
        const auto next = (cur == sliderseq::EndZoneMode::off)
            ? lastTopEnabledMode : sliderseq::EndZoneMode::off;
        processor.setTrackTopMode (trackIdx, next);
        syncFromProcessor (true);
        if (onSlotsChanged) onSlotsChanged();
    }

    void setTopMode (sliderseq::EndZoneMode m) {
        lastTopEnabledMode = m;
        processor.setTrackTopMode (trackIdx, m);
        syncFromProcessor (true);
        if (onSlotsChanged) onSlotsChanged();
    }

    void toggleBottomEnabled() {
        const auto snap = processor.snapshot();
        if (trackIdx < 0 || trackIdx >= snap->sequence.trackCount) return;
        const auto cur = snap->sequence.tracks[static_cast<size_t> (trackIdx)].bottomMode;
        const auto next = (cur == sliderseq::EndZoneMode::off)
            ? lastBotEnabledMode : sliderseq::EndZoneMode::off;
        processor.setTrackBottomMode (trackIdx, next);
        syncFromProcessor (true);
        if (onSlotsChanged) onSlotsChanged();
    }

    void setBottomMode (sliderseq::EndZoneMode m) {
        lastBotEnabledMode = m;
        processor.setTrackBottomMode (trackIdx, m);
        syncFromProcessor (true);
        if (onSlotsChanged) onSlotsChanged();
    }

    void setMidMode (sliderseq::MidRouteMode m) {
        processor.setTrackMidMode (trackIdx, m);
        syncFromProcessor (true);
        if (onSlotsChanged) onSlotsChanged();
    }

    void stepBeatForSlot (int slotIdx, int delta) {
        if (factoryBanks.empty()) return;
        const auto snap = processor.snapshot();
        if (trackIdx < 0 || trackIdx >= snap->sequence.trackCount) return;
        const auto& bank = factoryBanks[static_cast<size_t> (matchingBankIndex())];
        const auto& cur = snap->sequence.tracks[static_cast<size_t> (trackIdx)].patterns[static_cast<size_t> (slotIdx)];
        int matchedIdx = -1;
        for (int i = 0; i < sliderseq::slotsPerTrack; ++i) {
            if (trackpresets::patternsEqual (bank.patterns[static_cast<size_t> (i)], cur)) {
                matchedIdx = i;
                break;
            }
        }
        const int nextIdx = matchedIdx >= 0
            ? (matchedIdx + delta + sliderseq::slotsPerTrack) % sliderseq::slotsPerTrack
            : (delta > 0 ? 0 : sliderseq::slotsPerTrack - 1);
        const auto nextBeat = bank.patterns[static_cast<size_t> (nextIdx)];
        const int t = trackIdx;
        processor.editUndoable ("Step T" + std::to_string (t + 1) + " S" + std::to_string (slotIdx + 1) + ": " + nextBeat.name,
                                SliderRhythmMidiProcessor::UndoScope::patternSlot, t, slotIdx,
                                [t, slotIdx, nextBeat] (auto& s) {
            s.sequence.tracks[static_cast<size_t> (t)].patterns[static_cast<size_t> (slotIdx)] = nextBeat;
        });
        syncFromProcessor (true);
        if (onSlotsChanged) onSlotsChanged();
    }

    void swapSlotWith (int a, int b) {
        const auto snap = processor.snapshot();
        if (trackIdx < 0 || trackIdx >= snap->sequence.trackCount) return;
        const int liveZones = std::clamp (snap->sequence.tracks[static_cast<size_t> (trackIdx)].activeZones, 1, sliderseq::slotsPerTrack);
        if (a < 0 || b < 0 || a >= liveZones || b >= liveZones || a == b) return;
        const int t = trackIdx;
        processor.editUndoable ("Swap T" + std::to_string (t + 1) + " S" + std::to_string (a + 1) + "/S" + std::to_string (b + 1),
                                SliderRhythmMidiProcessor::UndoScope::singleTrack, t, 0,
                                [t, a, b] (auto& s) {
            auto& pats = s.sequence.tracks[static_cast<size_t> (t)].patterns;
            std::swap (pats[static_cast<size_t> (a)], pats[static_cast<size_t> (b)]);
        });
        syncFromProcessor (true);
        if (onSlotsChanged) onSlotsChanged();
    }

    void clearSlot (int slotIdx) {
        const int t = trackIdx;
        processor.editUndoable ("Clear T" + std::to_string (t + 1) + " S" + std::to_string (slotIdx + 1),
                                SliderRhythmMidiProcessor::UndoScope::patternSlot, t, slotIdx,
                                [t, slotIdx] (auto& s) {
            auto& pat = s.sequence.tracks[static_cast<size_t> (t)].patterns[static_cast<size_t> (slotIdx)];
            pat.steps.fill (false);
            pat.name = "Empty";
        });
        syncFromProcessor (true);
        if (onSlotsChanged) onSlotsChanged();
    }

    void deleteSlot (int slotIdx) {
        const auto snap = processor.snapshot();
        if (trackIdx < 0 || trackIdx >= snap->sequence.trackCount) return;
        const auto& liveTr = snap->sequence.tracks[static_cast<size_t> (trackIdx)];
        const int liveZones = std::clamp (liveTr.activeZones, 1, sliderseq::slotsPerTrack);
        if (liveZones <= 1 || slotIdx < 0 || slotIdx >= liveZones) return;
        const int t = trackIdx;
        const int nextZones = liveZones - 1;
        int adjustedSlot = liveTr.slot;
        processor.editUndoable ("Delete T" + std::to_string (t + 1) + " S" + std::to_string (slotIdx + 1),
                                SliderRhythmMidiProcessor::UndoScope::singleTrack, t, 0,
                                [t, slotIdx, nextZones, &adjustedSlot] (auto& s) {
            auto& tr = s.sequence.tracks[static_cast<size_t> (t)];
            for (int i = slotIdx; i + 1 < sliderseq::slotsPerTrack; ++i)
                tr.patterns[static_cast<size_t> (i)] = tr.patterns[static_cast<size_t> (i + 1)];
            auto emptyPat = sliderseq::Pattern {};
            emptyPat.name = "Empty";
            emptyPat.steps.fill (false);
            tr.patterns[static_cast<size_t> (sliderseq::slotsPerTrack - 1)] = emptyPat;
            tr.activeZones = nextZones;
            // Shift current live slot cleanly if it was at or above the deleted slot.
            if (sliderseq::isTrackInTopZone (tr.slot, nextZones + 1, tr.topMode))
                tr.slot = nextZones + 1;
            else if (tr.slot > slotIdx + 1)
                tr.slot = std::max (1, tr.slot - 1);
            tr.slot = sliderseq::clampTrackSlot (tr.slot, tr.activeZones, tr.bottomMode, tr.topMode);
            tr.lastPatternSlot = std::clamp (tr.lastPatternSlot, 1, tr.activeZones);
            adjustedSlot = tr.slot;
        });
        processor.setHostParamValue (t, "slot", static_cast<float> (adjustedSlot), true);
        syncFromProcessor (true);
        if (onSlotsChanged) onSlotsChanged();
    }

    void addSlot() {
        const auto snap = processor.snapshot();
        if (trackIdx < 0 || trackIdx >= snap->sequence.trackCount) return;
        const auto& liveTr = snap->sequence.tracks[static_cast<size_t> (trackIdx)];
        const int liveZones = std::clamp (liveTr.activeZones, 1, sliderseq::slotsPerTrack);
        if (liveZones >= sliderseq::slotsPerTrack) return;
        const int t = trackIdx;
        const int nextZones = liveZones + 1;
        const int prevSlot = liveTr.slot;
        int adjustedSlot = prevSlot;
        processor.editUndoable ("Add Slot S" + std::to_string (nextZones) + " on T" + std::to_string (t + 1),
                                SliderRhythmMidiProcessor::UndoScope::singleTrack, t, 0,
                                [t, nextZones, &adjustedSlot] (auto& s) {
            auto& tr = s.sequence.tracks[static_cast<size_t> (t)];
            const bool wasTop = sliderseq::isTrackInTopZone (tr.slot, tr.activeZones, tr.topMode);
            tr.activeZones = nextZones;
            if (wasTop)
                tr.slot = nextZones + 1;
            tr.slot = sliderseq::clampTrackSlot (tr.slot, tr.activeZones, tr.bottomMode, tr.topMode);
            adjustedSlot = tr.slot;
        });
        if (adjustedSlot != prevSlot)
            processor.setHostParamValue (t, "slot", static_cast<float> (adjustedSlot), true);
        syncFromProcessor (true);
        if (onSlotsChanged) onSlotsChanged();
    }

    void showTrackBankMenu() {
        const auto users = trackpresets::loadUserBanks();
        juce::PopupMenu m;
        m.addSectionHeader ("Load Full 12-Slot Bank (Undoable)");
        for (size_t i = 0; i < factoryBanks.size(); ++i)
            m.addItem (100 + static_cast<int> (i), juce::String (factoryBanks[i].name), true,
                       trackpresets::bankMatchesTrack (factoryBanks[i], cachedTrack));
        if (! users.empty()) {
            m.addSeparator();
            m.addSectionHeader ("User Track Banks");
            for (size_t i = 0; i < users.size(); ++i)
                m.addItem (1000 + static_cast<int> (i), juce::String (users[i].name), true,
                           trackpresets::bankMatchesTrack (users[i], cachedTrack));
        }
        m.setLookAndFeel (&lnf);
        juce::Component::SafePointer<SlotMapPopover> safe (this);
        m.showMenuAsync (juce::PopupMenu::Options().withTargetComponent (&bankBtn), [safe, users] (int res) {
            if (safe == nullptr || safe->detached || res <= 0) return;
            const int t = safe->trackIdx;
            if (res >= 100 && res < 100 + static_cast<int> (safe->factoryBanks.size())) {
                const auto bank = safe->factoryBanks[static_cast<size_t> (res - 100)];
                safe->processor.editUndoable ("Load Bank: " + bank.name,
                                              SliderRhythmMidiProcessor::UndoScope::singleTrack, t, 0,
                                              [t, bank] (auto& s) {
                    auto& tr = s.sequence.tracks[static_cast<size_t> (t)];
                    trackpresets::applyToTrack (bank, tr);
                    tr.activeZones = sliderseq::slotsPerTrack;
                });
            } else if (res >= 1000 && res < 1000 + static_cast<int> (users.size())) {
                const auto bank = users[static_cast<size_t> (res - 1000)];
                safe->processor.editUndoable ("Load User Bank: " + bank.name,
                                              SliderRhythmMidiProcessor::UndoScope::singleTrack, t, 0,
                                              [t, bank] (auto& s) {
                    auto& tr = s.sequence.tracks[static_cast<size_t> (t)];
                    trackpresets::applyToTrack (bank, tr);
                    tr.activeZones = sliderseq::slotsPerTrack;
                });
            }
            safe->syncFromProcessor (true);
            if (safe->onSlotsChanged) safe->onSlotsChanged();
        });
    }

    // Flat 1-level beat picker: puts this track's own drum bank beats directly at top level!
    void showFlatBeatMenuForSlot (int slotIdx) {
        const auto clip = onGetClipboard ? onGetClipboard() : std::nullopt;
        const auto curPat = cachedTrack.patterns[static_cast<size_t> (slotIdx)];
        static constexpr int kChoiceBase = 100;
        std::vector<sliderseq::Pattern> choices;
        const auto addChoice = [&] (juce::PopupMenu& targetMenu, const sliderseq::Pattern& beat, bool checkMatch) {
            choices.push_back (beat);
            const bool matched = checkMatch && trackpresets::patternsEqual (beat, curPat);
            targetMenu.addItem (kChoiceBase + static_cast<int> (choices.size()) - 1, juce::String (beat.name), true, matched);
        };

        juce::PopupMenu menu;
        if (! factoryBanks.empty()) {
            const auto& primary = factoryBanks[static_cast<size_t> (matchingBankIndex())];
            menu.addSectionHeader (juce::String (primary.name) + " Beats");
            for (const auto& beat : primary.patterns)
                addChoice (menu, beat, true);
            menu.addSeparator();
        }

        menu.addItem (1, "Copy S" + juce::String (slotIdx + 1).paddedLeft ('0', 2));
        menu.addItem (2, "Paste Into S" + juce::String (slotIdx + 1).paddedLeft ('0', 2), clip.has_value());
        menu.addSeparator();

        juce::PopupMenu otherBanks;
        for (const auto& bank : factoryBanks) {
            juce::PopupMenu sub;
            for (const auto& beat : bank.patterns)
                addChoice (sub, beat, false);
            otherBanks.addSubMenu (juce::String (bank.name), sub);
        }
        menu.addSubMenu ("All Factory Banks", otherBanks);

        juce::PopupMenu myBeats;
        const auto root = patternpresets::folder();
        auto groups = root.findChildFiles (juce::File::findDirectories, false);
        std::sort (groups.begin(), groups.end(), [] (const auto& a, const auto& b) {
            return a.getFileName().compareNatural (b.getFileName()) < 0;
        });
        for (const auto& group : groups) {
            juce::PopupMenu sub;
            for (const auto& beat : patternpresets::load (group)) addChoice (sub, beat, false);
            if (sub.getNumItems() > 0) myBeats.addSubMenu (group.getFileName(), sub);
        }
        {
            juce::PopupMenu sub;
            for (const auto& beat : patternpresets::load (root)) addChoice (sub, beat, false);
            if (sub.getNumItems() > 0) myBeats.addSubMenu ("Unsorted", sub);
        }
        menu.addSubMenu ("My Beats", myBeats, myBeats.getNumItems() > 0);

        menu.setLookAndFeel (&lnf);
        juce::Component::SafePointer<SlotMapPopover> safe (this);
        menu.showMenuAsync (juce::PopupMenu::Options().withTargetComponent (&rows[static_cast<size_t> (slotIdx)]->nameBtn),
                            [safe, slotIdx, curPat, clip, choices = std::move (choices)] (int res) {
            if (safe == nullptr || safe->detached || res <= 0) return;
            const int t = safe->trackIdx;
            if (res == 1) {
                if (safe->onCopyPattern) safe->onCopyPattern (curPat);
            } else if (res == 2 && clip.has_value()) {
                safe->processor.editUndoable ("Paste Slot " + std::to_string (slotIdx + 1),
                                              SliderRhythmMidiProcessor::UndoScope::patternSlot, t, slotIdx,
                                              [t, slotIdx, beat = *clip] (auto& s) {
                    s.sequence.tracks[static_cast<size_t> (t)].patterns[static_cast<size_t> (slotIdx)] = beat;
                });
                safe->syncFromProcessor (true);
                if (safe->onSlotsChanged) safe->onSlotsChanged();
            } else if (res >= kChoiceBase && res < kChoiceBase + static_cast<int> (choices.size())) {
                const auto beat = choices[static_cast<size_t> (res - kChoiceBase)];
                safe->processor.editUndoable ("Load Beat: " + beat.name,
                                              SliderRhythmMidiProcessor::UndoScope::patternSlot, t, slotIdx,
                                              [t, slotIdx, beat] (auto& s) {
                    s.sequence.tracks[static_cast<size_t> (t)].patterns[static_cast<size_t> (slotIdx)] = beat;
                });
                safe->syncFromProcessor (true);
                if (safe->onSlotsChanged) safe->onSlotsChanged();
            }
        });
    }

    void timerCallback() override {
        syncFromProcessor (false);
    }

    SliderRhythmMidiProcessor& processor;
    slidertheme::ThemeLookAndFeel& lnf;
    int trackIdx = 0;
    const std::vector<trackpresets::Bank>& factoryBanks;
    bool detached = false;
    uint64_t lastSeenVersion = 0;
    std::string cachedTrackName;
    int cachedActiveZones = 12;
    int cachedSlot = sliderseq::defaultTrackSlot;
    int cachedEditSlot = sliderseq::defaultTrackSlot - 1;
    sliderseq::EndZoneMode lastTopEnabledMode = sliderseq::EndZoneMode::thru;
    sliderseq::EndZoneMode lastBotEnabledMode = sliderseq::EndZoneMode::block;
    sliderseq::Track cachedTrack {};

    ControlButton bankBtn, addSlotBtn, midSeqBtn, midMixBtn;
    GlyphButton closeBtn;
    std::unique_ptr<EndZoneRow> topRow, botRow;
    std::array<std::unique_ptr<SlotRow>, sliderseq::slotsPerTrack> rows;
};

} // namespace sliderui
