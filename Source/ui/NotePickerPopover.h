#pragma once

#include "../ThemePalette.h"
#include "../PluginProcessor.h"
#include "Controls.h"
#include <juce_gui_basics/juce_gui_basics.h>
#include <algorithm>
#include <array>
#include <functional>
#include <vector>

namespace sliderui {

inline const char* gmDrumHitName (int midiNote) noexcept {
    switch (midiNote) {
        case 35: return "Kick 2";
        case 36: return "Kick";
        case 37: return "Rim / Stick";
        case 38: return "Snare";
        case 39: return "Clap";
        case 40: return "E.Snare";
        case 41: return "Lo Flr Tom";
        case 42: return "Closed HH";
        case 43: return "Hi Flr Tom";
        case 44: return "Pedal HH";
        case 45: return "Low Tom";
        case 46: return "Open HH";
        case 47: return "Lo-Mid Tom";
        case 48: return "Hi-Mid Tom";
        case 49: return "Crash 1";
        case 50: return "Hi Tom";
        case 51: return "Ride 1";
        case 52: return "China";
        case 53: return "Ride Bell";
        case 54: return "Tamb";
        case 55: return "Splash";
        case 56: return "Cowbell";
        case 57: return "Crash 2";
        case 58: return "Vibraslap";
        case 59: return "Ride 2";
        case 60: return "Hi Bongo";
        case 61: return "Lo Bongo";
        case 62: return "Mute Conga";
        case 63: return "Open Conga";
        case 64: return "Lo Conga";
        case 65: return "Hi Timbale";
        case 66: return "Lo Timbale";
        case 67: return "Hi Agogo";
        case 68: return "Lo Agogo";
        case 69: return "Cabasa";
        case 70: return "Maracas";
        case 75: return "Claves";
        case 76: return "Hi Wood";
        case 77: return "Lo Wood";
        case 80: return "Mute Tri";
        case 81: return "Open Tri";
        default: return "";
    }
}

// Non-modal Note Picker with two switchable visual interfaces:
// 1. 4x4 Pad Bank (bottom-left lowest, C1=36 default bank, GM hit names, other-track tags)
// 2. Marked 2-Octave Piano Keyboard (C-octave pitch marks, MIDI numbers, high-contrast other-track indicators)
// Plus live one-shot Audition trigger and atomic generation-stamped MIDI Input LISTEN capture.
class NotePickerPopover final : public juce::Component, private juce::Timer {
public:
    enum class Mode { pads = 0, keyboard = 1 };

    struct TrackNoteRef {
        int trackIndex = 0;
        int midiNote = 36;
        juce::String name;
    };

    std::function<void(int newNote)> onNoteSelected;
    std::function<void()> onRequestClose;
    std::function<void()> onListenStarted;
    std::function<void(Mode, bool)> onPrefsChanged;

    NotePickerPopover (SliderRhythmMidiProcessor& procIn,
                       slidertheme::ThemeLookAndFeel& lnfIn,
                       int trackIdxIn,
                       Mode initialMode = Mode::pads,
                       bool initialAudition = true)
        : proc (&procIn),
          lnf (&lnfIn),
          trackIdx (trackIdxIn),
          mode (initialMode),
          auditionEnabled (initialAudition),
          auditionBtn (initialAudition ? glyphs::Kind::speakerOn : glyphs::Kind::speakerOff, "Audition"),
          closeBtn (glyphs::Kind::closeCross, "Close Note Picker"),
          prevBtn (glyphs::Kind::chevronLeft, "Previous Range"),
          nextBtn (glyphs::Kind::chevronRight, "Next Range") {
        setOpaque (true);
        setLookAndFeel (lnf);
        setWantsKeyboardFocus (false);
        setMouseClickGrabsKeyboardFocus (false);

        syncFromProcessorSnapshot (true);

        padsModeBtn.setButtonText ("4x4 PADS");
        padsModeBtn.getProperties().set ("style", "segment");
        padsModeBtn.setTooltip ("4x4 drum pad grid (bottom-left lowest)");
        padsModeBtn.onClick = [this] { setMode (Mode::pads); };
        addAndMakeVisible (padsModeBtn);

        keysModeBtn.setButtonText ("KEYBOARD");
        keysModeBtn.getProperties().set ("style", "segment");
        keysModeBtn.setTooltip ("Marked 2-octave piano keyboard with C-octave and drum markers");
        keysModeBtn.onClick = [this] { setMode (Mode::keyboard); };
        addAndMakeVisible (keysModeBtn);

        noteEditLabel.setJustificationType (juce::Justification::centred);
        noteEditLabel.setEditable (true, true, false);
        noteEditLabel.setTooltip ("Click to type a MIDI note name or number (e.g. C1, D#2, or 36)");
        noteEditLabel.onTextChange = [this] {
            if (proc == nullptr) return;
            const int parsed = slidertheme::parseMidiNoteText (noteEditLabel.getText(), selectedNote);
            selectNoteFromUi (parsed, true, false);
            syncNoteEditText();
        };
        addAndMakeVisible (noteEditLabel);

        listenBtn.setButtonText ("LISTEN");
        listenBtn.getProperties().set ("style", "command");
        listenBtn.setTooltip ("Press a pad or key on your MIDI controller to assign its note immediately");
        listenBtn.onClick = [this] { toggleListen(); };
        addAndMakeVisible (listenBtn);

        auditionBtn.onClick = [this] {
            auditionEnabled = ! auditionEnabled;
            if (onPrefsChanged) onPrefsChanged (mode, auditionEnabled);
            refreshButtonStyles();
        };
        addAndMakeVisible (auditionBtn);

        closeBtn.setTooltip ("Close Note Picker");
        closeBtn.onClick = [this] { requestClose(); };
        addAndMakeVisible (closeBtn);

        prevBtn.setTooltip ("Previous pad bank or octave");
        prevBtn.onClick = [this] { stepRange (-1); };
        addAndMakeVisible (prevBtn);

        nextBtn.setTooltip ("Next pad bank or octave");
        nextBtn.onClick = [this] { stepRange (+1); };
        addAndMakeVisible (nextBtn);

        c1JumpBtn.setButtonText ("C1 DRUM");
        c1JumpBtn.getProperties().set ("style", "command");
        c1JumpBtn.setTooltip ("Jump to C1 (36) standard 4x4 Pad / GM drum bank");
        c1JumpBtn.onClick = [this] {
            if (mode == Mode::pads) padBankIdx = kDefaultDrumBankIdx;
            else kbStartNote = 36;
            repaint();
        };
        addAndMakeVisible (c1JumpBtn);

        c3JumpBtn.setButtonText ("C3");
        c3JumpBtn.getProperties().set ("style", "command");
        c3JumpBtn.setTooltip ("Jump to C3 (60) middle octave");
        c3JumpBtn.onClick = [this] {
            if (mode == Mode::pads) padBankIdx = bankIndexForNote (60);
            else kbStartNote = 60;
            repaint();
        };
        addAndMakeVisible (c3JumpBtn);

        disableKeyboardFocusTree (*this);
        setSize (420, 268);
        syncNoteEditText();
        refreshButtonStyles();
        startTimerHz (30);
    }

    ~NotePickerPopover() override {
        detachFromHost();
    }

    // Synchronously detaches from AudioProcessor and LookAndFeel before an async CallOutBox::dismiss()
    // can outlive the AU/VST3 editor or processor.
    void detachFromHost() noexcept {
        stopTimer();
        if (listening && proc != nullptr)
            proc->cancelNotePickerCapture (listenToken);
        listening = false;
        listenToken = 0u;
        proc = nullptr;
        lnf = nullptr;
        onNoteSelected = {};
        onRequestClose = {};
        onListenStarted = {};
        onPrefsChanged = {};
        setLookAndFeel (nullptr);
    }

    void refreshTheme() {
        if (lnf == nullptr) return;
        setLookAndFeel (lnf);
        refreshButtonStyles();
    }

    void setMode (Mode m) {
        if (mode == m) return;
        mode = m;
        if (onPrefsChanged) onPrefsChanged (mode, auditionEnabled);
        syncRangeToNote (selectedNote, false);
        refreshButtonStyles();
        repaint();
    }

    Mode getMode() const noexcept { return mode; }
    int getSelectedNote() const noexcept { return selectedNote; }
    int getPadBankStart() const noexcept { return kDrumBanks[static_cast<size_t> (padBankIdx)]; }
    int getKeyboardStartNote() const noexcept { return kbStartNote; }
    bool isAuditionEnabled() const noexcept { return auditionEnabled; }
    bool isListening() const noexcept { return listening; }

    void selectNoteFromUi (int note, bool shouldAudition = true, bool keepVisibleView = false) {
        if (proc == nullptr) return;
        syncFromProcessorSnapshot (false);
        if (trackRemoved) {
            requestClose();
            return;
        }
        selectedNote = std::clamp (note, 0, 127);
        syncRangeToNote (selectedNote, keepVisibleView);
        syncNoteEditText();
        if (onNoteSelected) onNoteSelected (selectedNote);
        if (shouldAudition && auditionEnabled && proc != nullptr && proc->isAuditionAvailable()) {
            // Always audition with live channel & velocity read from current snapshot.
            proc->triggerAuditionNote (trackChannel, selectedNote, trackVelocity);
        }
        repaint();
    }

    void resized() override {
        const int w = getWidth();
        padsModeBtn.setBounds (8, 6, 72, 22);
        keysModeBtn.setBounds (82, 6, 76, 22);
        noteEditLabel.setBounds (164, 6, 72, 22);
        closeBtn.setBounds (w - 30, 6, 22, 22);
        auditionBtn.setBounds (closeBtn.getX() - 30, 6, 26, 22);
        listenBtn.setBounds (auditionBtn.getX() - 62, 6, 58, 22);

        prevBtn.setBounds (8, 35, 24, 20);
        nextBtn.setBounds (188, 35, 24, 20);
        c3JumpBtn.setBounds (w - 42, 35, 34, 20);
        c1JumpBtn.setBounds (w - 108, 35, 62, 20);
    }

    void paint (juce::Graphics& g) override {
        if (lnf == nullptr) return;
        const auto& p = lnf->currentPalette();
        const int w = getWidth();
        const int h = getHeight();
        g.fillAll (p.chassis);
        g.setColour (p.panelWell);
        g.fillRect (0, 0, w, 32);
        g.setColour (p.hairline);
        g.drawHorizontalLine (32, 0.0f, static_cast<float> (w));
        g.drawHorizontalLine (59, 8.0f, static_cast<float> (w - 8));
        g.drawHorizontalLine (h - 24, 8.0f, static_cast<float> (w - 8));

        // Subtle recessed frame around the direct-type note box
        const auto ne = noteEditLabel.getBounds().toFloat();
        g.setColour (p.capSurface);
        g.fillRoundedRectangle (ne, 2.0f);
        g.setColour (p.controlBorder);
        g.drawRoundedRectangle (ne.reduced (0.5f), 2.0f, 1.0f);

        g.setFont (slidertheme::resolveFontControl (lnf));
        g.setColour (p.ink);
        const int rStart = (mode == Mode::pads) ? getPadBankStart() : kbStartNote;
        const int rEnd = std::min (127, rStart + (mode == Mode::pads ? 15 : 23));
        const juce::String rangeTxt = slidertheme::midiNoteName (rStart) + juce::String::fromUTF8 (" \xe2\x80\x93 ")
                                    + slidertheme::midiNoteName (rEnd) + " (" + juce::String (rStart) + "-" + juce::String (rEnd) + ")";
        g.drawText (rangeTxt, 34, 35, 152, 20, juce::Justification::centred, false);

        const auto surface = surfaceArea();
        if (mode == Mode::pads)
            paintDrumPads (g, surface, p);
        else
            paintKeyboard (g, surface, p);

        const int inspectNote = (hoveredNote >= 0) ? hoveredNote : selectedNote;
        const auto sep = juce::String::fromUTF8 (" \xc2\xb7 ");
        juce::String footer;
        if (listening) {
            footer = "LISTENING FOR MIDI NOTE ON...  (PRESS ANY PAD / KEY)";
            g.setColour (p.accentInk);
        } else {
            footer = "T" + juce::String (trackIdx + 1).paddedLeft ('0', 2) + " " + trackName + sep
                   + slidertheme::midiNoteName (inspectNote) + " (" + juce::String (inspectNote) + ")";
            const char* gm = gmDrumHitName (inspectNote);
            if (gm[0] != '\0') footer += sep + juce::String (gm);
            if (const auto* other = findOtherTrackUsing (inspectNote))
                footer += "  [T" + juce::String (other->trackIndex + 1).paddedLeft ('0', 2) + " " + other->name + "]";
            if (auditionEnabled && ! auditionAvailable)
                footer += "  (AUD MUTED: BYPASS)";
            g.setColour (hoveredNote >= 0 ? p.ink : p.mutedInk);
        }
        g.setFont (slidertheme::resolveFontControl (lnf));
        g.drawFittedText (footer, 10, h - 22, w - 20, 18, juce::Justification::centredLeft, 1, 0.85f);

        g.setColour (p.controlBorder);
        g.drawRect (getLocalBounds().toFloat().reduced (0.5f), 1.2f);
    }

    void mouseMove (const juce::MouseEvent& event) override {
        const int n = hitTestNote (event.position);
        if (n != hoveredNote) {
            hoveredNote = n;
            repaint();
        }
    }

    void mouseExit (const juce::MouseEvent&) override {
        if (hoveredNote != -1) {
            hoveredNote = -1;
            repaint();
        }
    }

    void mouseDown (const juce::MouseEvent& event) override {
        if (proc == nullptr || ! event.mods.isLeftButtonDown()) return;
        const int n = hitTestNote (event.position);
        if (n >= 0 && n <= 127) {
            if (listening) {
                proc->cancelNotePickerCapture (listenToken);
                listening = false;
                listenToken = 0u;
                refreshButtonStyles();
            }
            const bool isSecondClickOfSameNote = (event.getNumberOfClicks() >= 2 && n == lastClickedNote);
            lastClickedNote = n;
            // Keep visible keyboard/pad window stationary when clicking an already-visible note
            // so double-clicking C2 (48) never jumps the range before mouseDoubleClick arrives!
            selectNoteFromUi (n, ! isSecondClickOfSameNote, true);
        }
    }

    void mouseDoubleClick (const juce::MouseEvent&) override {
        // Confirm the note already selected on mouseDown without re-hit-testing a shifted range.
        if (lastClickedNote >= 0 && lastClickedNote <= 127)
            requestClose();
    }

    // Exposed for automated unit & visual tests.
    juce::Rectangle<float> padRectForOffset (int offset0to15) const noexcept {
        const auto area = surfaceArea().toFloat();
        const int col = offset0to15 % 4;
        const int rowFromBottom = offset0to15 / 4;
        const int row = 3 - rowFromBottom; // Standard 4x4 drum pad bank: bottom-left is lowest.
        constexpr float gap = 5.0f;
        const float pw = (area.getWidth() - 3.0f * gap) / 4.0f;
        const float ph = (area.getHeight() - 3.0f * gap) / 4.0f;
        return { area.getX() + col * (pw + gap), area.getY() + row * (ph + gap), pw, ph };
    }

    juce::Rectangle<float> keyboardRectForOffset (int offset0to23) const noexcept {
        return keyboardKeyRect (offset0to23, surfaceArea().toFloat());
    }

    int hitTestNote (juce::Point<float> pt) const noexcept {
        const auto area = surfaceArea().toFloat();
        if (! area.contains (pt)) return -1;

        if (mode == Mode::pads) {
            const int base = getPadBankStart();
            for (int off = 0; off < 16; ++off) {
                const int n = base + off;
                if (n > 127) continue;
                if (padRectForOffset (off).contains (pt))
                    return n;
            }
            return -1;
        }

        // Keyboard: test raised black keys FIRST so overlaps hit black keys cleanly.
        for (int off = 0; off < 24; ++off) {
            const int n = kbStartNote + off;
            if (n > 127 || ! isBlackKey (n)) continue;
            if (keyboardKeyRect (off, area).contains (pt))
                return n;
        }
        for (int off = 0; off < 24; ++off) {
            const int n = kbStartNote + off;
            if (n > 127 || isBlackKey (n)) continue;
            if (keyboardKeyRect (off, area).contains (pt))
                return n;
        }
        return -1;
    }

private:
    // Aligned to C1 (36..51) standard 16-pad drum bank while covering every MIDI note 0..127.
    static constexpr std::array<int, 9> kDrumBanks { 0, 4, 20, 36, 52, 68, 84, 100, 112 };
    static constexpr int kDefaultDrumBankIdx = 3; // C1..D#2 (36..51)

    static bool isBlackKey (int midiNote) noexcept {
        const int semi = midiNote % 12;
        return semi == 1 || semi == 3 || semi == 6 || semi == 8 || semi == 10;
    }

    static int bankIndexForNote (int note) noexcept {
        if (note >= 36 && note <= 51) return kDefaultDrumBankIdx;
        for (int i = static_cast<int> (kDrumBanks.size()) - 1; i >= 0; --i) {
            const int start = kDrumBanks[static_cast<size_t> (i)];
            if (note >= start && note < start + 16) return i;
        }
        return kDefaultDrumBankIdx;
    }

    void requestClose() {
        if (onRequestClose) onRequestClose();
    }

    bool keyPressed (const juce::KeyPress&) override { return false; }
    bool keyStateChanged (bool) override { return false; }

    void syncRangeToNote (int note, bool onlyIfOutOfView) noexcept {
        const int clamped = std::clamp (note, 0, 127);
        const int curPadStart = getPadBankStart();
        if (! onlyIfOutOfView || clamped < curPadStart || clamped >= curPadStart + 16)
            padBankIdx = bankIndexForNote (clamped);
        if (! onlyIfOutOfView || clamped < kbStartNote || clamped >= kbStartNote + 24) {
            const int cOct = (clamped / 12) * 12;
            kbStartNote = std::clamp (cOct, 0, 104);
        }
    }

    void syncFromProcessorSnapshot (bool isInitial) {
        if (proc == nullptr) return;
        const auto snap = proc->snapshot();
        lastSnapVersion = snap->snapshotVersion;
        auditionAvailable = proc->isAuditionAvailable();
        if (trackIdx < 0 || trackIdx >= snap->sequence.trackCount) {
            trackRemoved = true;
            return;
        }
        trackRemoved = false;
        const auto& tr = snap->sequence.tracks[static_cast<size_t> (trackIdx)];
        const int liveNote = std::clamp (tr.midiNote, 0, 127);
        trackChannel = std::clamp (tr.midiChannel, 1, 16);
        trackVelocity = std::clamp (tr.velocity, 1, 127);
        trackName = juce::String (tr.name);
        if (isInitial || liveNote != selectedNote) {
            selectedNote = liveNote;
            syncRangeToNote (selectedNote, ! isInitial);
            syncNoteEditText();
        }
        otherTracks.clear();
        otherTracks.reserve (static_cast<size_t> (snap->sequence.trackCount));
        for (int i = 0; i < snap->sequence.trackCount; ++i) {
            const auto& ot = snap->sequence.tracks[static_cast<size_t> (i)];
            otherTracks.push_back ({ i, ot.midiNote, juce::String (ot.name) });
        }
    }

    void stepRange (int delta) {
        if (mode == Mode::pads) {
            padBankIdx = std::clamp (padBankIdx + delta, 0, static_cast<int> (kDrumBanks.size()) - 1);
        } else {
            kbStartNote = std::clamp (kbStartNote + delta * 12, 0, 104);
        }
        repaint();
    }

    void toggleListen() {
        if (proc == nullptr) return;
        if (listening) {
            proc->cancelNotePickerCapture (listenToken);
            listening = false;
            listenToken = 0u;
        } else {
            if (onListenStarted) onListenStarted();
            listenToken = proc->armNotePickerCapture();
            listening = true;
        }
        refreshButtonStyles();
        repaint();
    }

    void timerCallback() override {
        if (proc == nullptr) {
            stopTimer();
            return;
        }

        const bool availNow = proc->isAuditionAvailable();
        const uint64_t verNow = proc->stateVersion();
        if (verNow != lastSnapVersion || availNow != auditionAvailable) {
            syncFromProcessorSnapshot (false);
            if (trackRemoved) {
                requestClose();
                return;
            }
            refreshButtonStyles();
        }

        if (! listening) return;
        // Single atomic generation-stamped poll prevents dropping a note between poll & armed checks.
        const auto polled = proc->pollNotePickerCapture (listenToken);
        if (polled.capturedNote >= 0 && polled.capturedNote <= 127) {
            listening = false;
            listenToken = 0u;
            refreshButtonStyles();
            selectNoteFromUi (polled.capturedNote, false, false);
        } else if (! polled.stillArmed) {
            listening = false;
            listenToken = 0u;
            refreshButtonStyles();
        }
    }

    void syncNoteEditText() {
        if (noteEditLabel.isBeingEdited()) return;
        noteEditLabel.setText (slidertheme::midiNoteName (selectedNote) + " " + juce::String (selectedNote),
                               juce::dontSendNotification);
    }

    void refreshButtonStyles() {
        if (lnf == nullptr) return;
        const auto& p = lnf->currentPalette();
        padsModeBtn.getProperties().set ("segmentActive", mode == Mode::pads);
        keysModeBtn.getProperties().set ("segmentActive", mode == Mode::keyboard);
        padsModeBtn.setColour (juce::TextButton::textColourOffId, mode == Mode::pads ? p.ink : p.mutedInk);
        keysModeBtn.setColour (juce::TextButton::textColourOffId, mode == Mode::keyboard ? p.ink : p.mutedInk);

        noteEditLabel.setFont (slidertheme::resolveFontControl (lnf));
        if (! noteEditLabel.isBeingEdited()) {
            noteEditLabel.setColour (juce::Label::textColourId, p.ink);
            noteEditLabel.setColour (juce::Label::backgroundColourId, juce::Colours::transparentBlack);
            noteEditLabel.setColour (juce::Label::outlineColourId, juce::Colours::transparentBlack);
        }
        noteEditLabel.setColour (juce::Label::textWhenEditingColourId, p.ink);
        noteEditLabel.setColour (juce::Label::backgroundWhenEditingColourId, p.panelWell);
        noteEditLabel.setColour (juce::Label::outlineWhenEditingColourId, p.orange);
        syncNoteEditText();

        listenBtn.setColour (juce::TextButton::buttonColourId, listening ? p.orange : juce::Colours::transparentBlack);
        listenBtn.setColour (juce::TextButton::textColourOffId, listening ? p.onAccent : p.ink);
        listenBtn.getProperties().set ("statusLed", static_cast<int64_t> ((listening ? p.onAccent : p.mutedInk).getARGB()));

        const bool audLit = auditionEnabled && auditionAvailable;
        auditionBtn.setGlyphKind (auditionEnabled ? glyphs::Kind::speakerOn : glyphs::Kind::speakerOff);
        auditionBtn.setColour (juce::TextButton::buttonColourId, audLit ? p.cyanTint : juce::Colours::transparentBlack);
        auditionBtn.setColour (juce::TextButton::textColourOffId, audLit ? p.cyan : p.mutedInk);
        auditionBtn.setTooltip (auditionAvailable
            ? (auditionEnabled ? "Audition ON - click pads or piano keys to hear live preview"
                               : "Audition OFF - click to enable live note preview")
            : "Live preview paused while plugin is bypassed");

        closeBtn.setColour (juce::TextButton::textColourOffId, p.mutedInk);
        prevBtn.setColour (juce::TextButton::textColourOffId, p.ink);
        nextBtn.setColour (juce::TextButton::textColourOffId, p.ink);
        c1JumpBtn.setColour (juce::TextButton::textColourOffId, p.mutedInk);
        c3JumpBtn.setColour (juce::TextButton::textColourOffId, p.mutedInk);
        repaint();
    }

    juce::Rectangle<int> surfaceArea() const noexcept {
        return { 8, 64, std::max (80, getWidth() - 16), std::max (80, getHeight() - 94) };
    }

    const TrackNoteRef* findOtherTrackUsing (int note) const noexcept {
        for (const auto& ref : otherTracks)
            if (ref.trackIndex != trackIdx && ref.midiNote == note)
                return &ref;
        return nullptr;
    }

    void paintDrumPads (juce::Graphics& g, juce::Rectangle<int> area, const slidertheme::ThemePalette& p) const {
        juce::ignoreUnused (area);
        const int base = getPadBankStart();
        const auto micro = slidertheme::resolveFontMicro (lnf, lnf != nullptr ? lnf->getUiScale() : 1.0f);

        for (int off = 0; off < 16; ++off) {
            const int n = base + off;
            const auto r = padRectForOffset (off);
            if (n > 127) {
                g.setColour (p.panelWell.withAlpha (0.4f));
                g.fillRoundedRectangle (r, 3.0f);
                continue;
            }
            const bool isSel = (n == selectedNote);
            const bool isHov = (n == hoveredNote);
            const auto* other = findOtherTrackUsing (n);

            const auto bg = isSel ? p.orangeTint : (isHov ? p.capSurface.brighter (p.isDark ? 0.08f : -0.04f) : p.capSurface);
            const auto border = isSel ? p.orange : (isHov ? p.ink : (other != nullptr ? p.cyan.withAlpha (0.65f) : p.hairline));
            g.setColour (bg);
            g.fillRoundedRectangle (r, 3.0f);
            g.setColour (border);
            g.drawRoundedRectangle (r.reduced (0.5f), 3.0f, isSel ? 1.6f : 1.0f);

            g.setFont (slidertheme::resolveFontControl (lnf));
            g.setColour (isSel ? p.accentInk : p.ink);
            g.drawText (slidertheme::midiNoteName (n), static_cast<int> (r.getX() + 5), static_cast<int> (r.getY() + 3),
                        static_cast<int> (r.getWidth() * 0.55f), 14, juce::Justification::centredLeft, false);

            g.setFont (micro);
            if (other != nullptr) {
                const auto badge = juce::Rectangle<float> (r.getRight() - 28.0f, r.getY() + 3.0f, 24.0f, 12.0f);
                g.setColour (p.cyanTint);
                g.fillRoundedRectangle (badge, 2.0f);
                g.setColour (p.cyan);
                g.drawText ("T" + juce::String (other->trackIndex + 1).paddedLeft ('0', 2),
                            badge.toNearestInt(), juce::Justification::centred, false);
            } else {
                g.setColour (isSel ? p.accentInk.withAlpha (0.85f) : p.mutedInk);
                g.drawText (juce::String (n), static_cast<int> (r.getRight() - 28), static_cast<int> (r.getY() + 3),
                            23, 13, juce::Justification::centredRight, false);
            }

            const char* gm = gmDrumHitName (n);
            const juce::String sub = (other != nullptr) ? other->name
                                   : (gm[0] != '\0' ? juce::String (gm) : ("PAD " + juce::String (off + 1)));
            g.setFont (micro);
            g.setColour (isSel ? p.ink : p.mutedInk);
            g.drawFittedText (sub, static_cast<int> (r.getX() + 5), static_cast<int> (r.getBottom() - 16),
                              static_cast<int> (r.getWidth() - 10), 13, juce::Justification::centredLeft, 1, 0.78f);

            if (isSel) {
                g.setColour (p.orange);
                g.fillEllipse (r.getRight() - 9.0f, r.getBottom() - 9.0f, 4.5f, 4.5f);
            }
        }
    }

    juce::Rectangle<float> keyboardKeyRect (int offset0to23, juce::Rectangle<float> area) const noexcept {
        int totalWhite = 0;
        for (int o = 0; o < 24 && (kbStartNote + o) <= 127; ++o)
            if (! isBlackKey (kbStartNote + o)) ++totalWhite;
        totalWhite = std::max (1, totalWhite);
        const float ww = area.getWidth() / static_cast<float> (totalWhite);

        int whiteBefore = 0;
        for (int o = 0; o < offset0to23 && (kbStartNote + o) <= 127; ++o)
            if (! isBlackKey (kbStartNote + o)) ++whiteBefore;

        const int n = kbStartNote + offset0to23;
        if (! isBlackKey (n)) {
            return { area.getX() + whiteBefore * ww, area.getY(), ww - 1.0f, area.getHeight() };
        }
        const float bw = ww * 0.64f;
        const float bh = area.getHeight() * 0.60f;
        const float bx = area.getX() + whiteBefore * ww - bw * 0.5f;
        return { bx, area.getY(), bw, bh };
    }

    void paintKeyboard (juce::Graphics& g, juce::Rectangle<int> areaInt, const slidertheme::ThemePalette& p) const {
        const auto area = areaInt.toFloat();
        const auto micro = slidertheme::resolveFontMicro (lnf, lnf != nullptr ? lnf->getUiScale() : 1.0f);
        const auto whiteBase = p.isDark ? juce::Colour (0xffd8d4cb) : juce::Colour (0xfffaf8f3);
        const auto blackBase = p.isDark ? juce::Colour (0xff191918) : juce::Colour (0xff262522);
        // Dedicated high-contrast other-track dot colours per key surface (> 5.5:1 on white keys, > 9:1 on black keys!).
        const auto dotOnWhite = juce::Colour (0xff005f7d);
        const auto dotOnBlack = juce::Colour (0xff48c8f5);

        // 1) White keys
        for (int off = 0; off < 24; ++off) {
            const int n = kbStartNote + off;
            if (n > 127 || isBlackKey (n)) continue;
            const auto r = keyboardKeyRect (off, area);
            const bool isSel = (n == selectedNote);
            const bool isHov = (n == hoveredNote);
            const auto* other = findOtherTrackUsing (n);

            const auto fill = isSel ? p.orange : (isHov ? whiteBase.darker (0.10f) : whiteBase);
            g.setColour (fill);
            g.fillRoundedRectangle (r, 2.0f);
            g.setColour (p.controlBorder);
            g.drawRoundedRectangle (r.reduced (0.4f), 2.0f, 0.9f);

            const int semi = n % 12;
            const bool isC = (semi == 0);
            g.setFont (isC ? slidertheme::resolveFontControl (lnf) : micro);
            g.setColour (isSel ? p.onAccent : (isC ? juce::Colour (0xff1a1917) : juce::Colour (0xff66625a)));
            const juce::String lbl = isC ? slidertheme::midiNoteName (n) : slidertheme::midiNoteName (n).substring (0, 1);
            g.drawText (lbl, static_cast<int> (r.getX()), static_cast<int> (r.getBottom() - 26),
                        static_cast<int> (r.getWidth()), 14, juce::Justification::centred, false);
            if (isC) {
                g.setFont (micro);
                g.setColour (isSel ? p.onAccent.withAlpha (0.85f) : juce::Colour (0xff66625a));
                g.drawText (juce::String (n), static_cast<int> (r.getX()), static_cast<int> (r.getBottom() - 13),
                            static_cast<int> (r.getWidth()), 11, juce::Justification::centred, false);
            }
            if (other != nullptr) {
                const auto dotRect = juce::Rectangle<float> (r.getCentreX() - 3.5f, r.getBottom() - 37.0f, 7.0f, 7.0f);
                g.setColour (isSel ? p.onAccent : dotOnWhite);
                g.fillEllipse (dotRect);
                g.setColour (isSel ? p.orange.darker (0.35f) : whiteBase.brighter (0.25f));
                g.drawEllipse (dotRect, 0.8f);
            }
        }

        // 2) Raised Black keys
        for (int off = 0; off < 24; ++off) {
            const int n = kbStartNote + off;
            if (n > 127 || ! isBlackKey (n)) continue;
            const auto r = keyboardKeyRect (off, area);
            const bool isSel = (n == selectedNote);
            const bool isHov = (n == hoveredNote);
            const auto* other = findOtherTrackUsing (n);

            const auto fill = isSel ? p.orange : (isHov ? blackBase.brighter (0.14f) : blackBase);
            g.setColour (fill);
            g.fillRoundedRectangle (r, 2.0f);
            g.setColour (isSel ? p.accentInk : p.hairline);
            g.drawRoundedRectangle (r.reduced (0.4f), 2.0f, 0.9f);

            if (isSel || isHov) {
                g.setFont (micro);
                g.setColour (isSel ? p.onAccent : juce::Colour (0xffedebe6));
                g.drawFittedText (slidertheme::midiNoteName (n).substring (0, 2),
                                  static_cast<int> (r.getX()), static_cast<int> (r.getBottom() - 15),
                                  static_cast<int> (r.getWidth()), 12, juce::Justification::centred, 1, 0.72f);
            }
            if (other != nullptr) {
                const auto dotRect = juce::Rectangle<float> (r.getCentreX() - 3.0f, r.getBottom() - 25.0f, 6.0f, 6.0f);
                g.setColour (isSel ? p.onAccent : dotOnBlack);
                g.fillEllipse (dotRect);
                g.setColour (juce::Colours::black.withAlpha (0.55f));
                g.drawEllipse (dotRect, 0.8f);
            }
        }
    }

    SliderRhythmMidiProcessor* proc = nullptr;
    slidertheme::ThemeLookAndFeel* lnf = nullptr;
    int trackIdx = 0;
    int selectedNote = 36;
    int hoveredNote = -1;
    int lastClickedNote = -1;
    int trackChannel = 10;
    int trackVelocity = 100;
    juce::String trackName;
    std::vector<TrackNoteRef> otherTracks;
    uint64_t lastSnapVersion = 0;
    bool trackRemoved = false;
    bool auditionAvailable = true;

    Mode mode = Mode::pads;
    int padBankIdx = kDefaultDrumBankIdx;
    int kbStartNote = 36;
    bool listening = false;
    uint32_t listenToken = 0u;
    bool auditionEnabled = true;

    juce::TextButton padsModeBtn, keysModeBtn, listenBtn;
    slidertheme::AlignedSliderLabel noteEditLabel;
    GlyphButton auditionBtn, closeBtn, prevBtn, nextBtn;
    juce::TextButton c1JumpBtn, c3JumpBtn;
};

} // namespace sliderui
