#pragma once

#include "../ThemePalette.h"
#include "../PluginProcessor.h"
#include "../SequencerEngine.h"
#include "Controls.h"
#include <juce_gui_basics/juce_gui_basics.h>
#include <algorithm>
#include <array>
#include <cmath>
#include <functional>
#include <memory>

namespace sliderui {

// Distinct, restrained palette accents for Macro Zones Z1..Z8.
inline juce::Colour macroZoneAccentColour (int zoneIndex, const slidertheme::ThemePalette& p) noexcept {
    switch (zoneIndex % 4) {
        case 0: return p.orange;
        case 1: return p.cyan;
        case 2: return p.isDark ? juce::Colour (0xffd6a64f) : juce::Colour (0xffa87416);
        case 3: return p.isDark ? juce::Colour (0xff6db38b) : juce::Colour (0xff2b7a52);
        default: return p.orange;
    }
}

// Compact crosshair drag handle that initiates a direct drag-to-bind modulation drop onto any TrackStrip control.
class MacroDragBadge final : public juce::Component, public juce::SettableTooltipClient {
public:
    MacroDragBadge (slidertheme::ThemeLookAndFeel& lnfIn, int trackIdxIn, int zoneIdxIn)
        : lnf (lnfIn), trackIdx (trackIdxIn), zoneIdx (zoneIdxIn) {
        setWantsKeyboardFocus (false);
        setMouseClickGrabsKeyboardFocus (false);
        setMouseCursor (juce::MouseCursor::DraggingHandCursor);
    }

    void setAccentColour (juce::Colour col) {
        accent = col;
        hasAccent = true;
        repaint();
    }

    void clearAccentColour() {
        hasAccent = false;
        repaint();
    }

    void setZoneIndex (int idx) noexcept { zoneIdx = idx; }

    static juce::String makeDragPayload (int trackIndex, int zoneIndex) {
        return "slider_macro_bind:" + juce::String (trackIndex) + ":" + juce::String (zoneIndex);
    }

    static bool parseDragPayload (const juce::var& desc, int& outTrack, int& outZone) {
        const auto s = desc.toString();
        if (! s.startsWith ("slider_macro_bind:")) return false;
        const auto rest = s.substring (18);
        const int colon = rest.indexOfChar (':');
        if (colon <= 0) return false;
        outTrack = rest.substring (0, colon).getIntValue();
        outZone = rest.substring (colon + 1).getIntValue();
        return true;
    }

    void mouseEnter (const juce::MouseEvent&) override { hovered = true; repaint(); }
    void mouseExit (const juce::MouseEvent&) override { hovered = false; repaint(); }

    void mouseDown (const juce::MouseEvent&) override {
        dragStarted = false;
        pressed = true;
        repaint();
    }

    void mouseDrag (const juce::MouseEvent& e) override {
        if (dragStarted || e.getDistanceFromDragStart() < 3) return;
        if (auto* container = juce::DragAndDropContainer::findParentDragContainerFor (this)) {
            dragStarted = true;
            const auto& p = lnf.currentPalette();
            juce::Image badgeImg (juce::Image::ARGB, 92, 24, true);
            {
                juce::Graphics g (badgeImg);
                g.setColour (p.capSurface.withAlpha (0.94f));
                g.fillRoundedRectangle (0.5f, 0.5f, 91.0f, 23.0f, 3.0f);
                const auto borderCol = hasAccent ? accent : p.orange;
                g.setColour (borderCol);
                g.drawRoundedRectangle (0.5f, 0.5f, 91.0f, 23.0f, 3.0f, 1.4f);
                g.setFont (lnf.fontMicro());
                g.setColour (p.ink);
                const juce::String tag = zoneIdx >= 0
                    ? ("MACRO Z" + juce::String (zoneIdx + 1))
                    : ("T" + juce::String (trackIdx + 1).paddedLeft ('0', 2) + " MACRO");
                g.drawText (tag, 4, 0, 84, 24, juce::Justification::centred, false);
            }
            container->startDragging (makeDragPayload (trackIdx, zoneIdx), this,
                                      juce::ScaledImage (badgeImg), true, nullptr, &e.source);
        }
    }

    void mouseUp (const juce::MouseEvent&) override {
        pressed = false;
        dragStarted = false;
        repaint();
    }

    void paint (juce::Graphics& g) override {
        const auto& p = lnf.currentPalette();
        const auto b = getLocalBounds().toFloat().reduced (0.5f);
        const auto col = hasAccent ? accent : p.orange;

        g.setColour (pressed ? p.panelWell : (hovered ? p.capSurface : p.panelWell.withAlpha (0.75f)));
        g.fillRoundedRectangle (b, 2.0f);
        g.setColour (hovered || pressed ? col : p.controlBorder);
        g.drawRoundedRectangle (b, 2.0f, 1.0f);

        const float cx = b.getCentreX();
        const float cy = b.getCentreY();
        const float r = std::min (b.getWidth(), b.getHeight()) * 0.24f;
        g.setColour (hovered || pressed ? col : p.ink.withAlpha (0.85f));
        g.drawEllipse (cx - r, cy - r, r * 2.0f, r * 2.0f, 1.2f);
        g.drawLine (cx - r - 2.2f, cy, cx + r + 2.2f, cy, 1.2f);
        g.drawLine (cx, cy - r - 2.2f, cx, cy + r + 2.2f, 1.2f);
    }

private:
    slidertheme::ThemeLookAndFeel& lnf;
    int trackIdx = 0;
    int zoneIdx = -1;
    juce::Colour accent;
    bool hasAccent = false;
    bool hovered = false;
    bool pressed = false;
    bool dragStarted = false;
};

// Non-modal, zero-keyboard-capture Macro Zone Editor Popover (1..8 zones, custom start%..end% with deadzones,
// unipolar single-direction target mapping, live 0..100% range timeline, and drag-to-bind handles).
class MacroEditorPopover final : public juce::Component,
                                 private juce::Timer {
public:
    static constexpr int kPopoverWidth = 466;
    static constexpr int kHeaderH = 34;
    static constexpr int kTimelineH = 56;
    static constexpr int kColHeaderH = 16;
    static constexpr int kRowH = 30;
    static constexpr int kFooterH = 34;

    std::function<void()> onRequestClose;
    std::function<void()> onZonesChanged;
    std::function<void()> onPreferredSizeChanged;

    bool keyPressed (const juce::KeyPress&) override { return false; }
    bool keyStateChanged (bool) override { return false; }

    MacroEditorPopover (SliderRhythmMidiProcessor& procIn, slidertheme::ThemeLookAndFeel& lnfIn, int trackIdxIn)
        : processor (procIn), lnf (lnfIn), trackIdx (trackIdxIn),
          closeBtn (glyphs::Kind::closeCross, "Close Macro Editor") {
        setOpaque (true);
        setLookAndFeel (&lnf);
        setWantsKeyboardFocus (false);
        setMouseClickGrabsKeyboardFocus (false);

        presetBtn.setButtonText ("PRESET");
        presetBtn.getProperties().set ("style", "command");
        presetBtn.getProperties().set ("dropdown", true);
        presetBtn.setTooltip ("Load an editable multi-zone Macro preset (Build Up, Roll, Density+, Humanize, or Reset)");
        presetBtn.onClick = [this] { showPresetMenu(); };
        addAndMakeVisible (presetBtn);

        closeBtn.setTooltip ("Close Macro Editor");
        closeBtn.onClick = [this] { if (onRequestClose) onRequestClose(); };
        addAndMakeVisible (closeBtn);

        addZoneBtn.getProperties().set ("style", "command");
        addZoneBtn.setTooltip ("Add a new Macro zone (up to 8 independent range zones)");
        addZoneBtn.onClick = [this] { addZone(); };
        addAndMakeVisible (addZoneBtn);

        for (int i = 0; i < sliderseq::maxMacroZones; ++i) {
            auto row = std::make_unique<ZoneRowControls> (lnf, trackIdx, i);
            row->onTargetClick = [this, i] { showTargetMenuForZone (i); };
            row->onStartChanged = [this, i] (int v) { updateZoneStart (i, v); };
            row->onEndChanged = [this, i] (int v) { updateZoneEnd (i, v); };
            row->onTargetValueChanged = [this, i] (int v) { updateZoneTargetValue (i, v); };
            row->onDeleteClick = [this, i] { deleteZone (i); };
            addChildComponent (*row);
            rows[static_cast<size_t> (i)] = std::move (row);
        }

        disableKeyboardFocusTree (*this);
        syncFromProcessor (true);
        startTimerHz (24);
    }

    ~MacroEditorPopover() override {
        stopTimer();
        detachFromHost();
    }

    void detachFromHost() noexcept {
        detached = true;
        stopTimer();
        onRequestClose = nullptr;
        onZonesChanged = nullptr;
        onPreferredSizeChanged = nullptr;
        setLookAndFeel (nullptr);
    }

    int getTrackIndex() const noexcept { return trackIdx; }

    int preferredHeight() const noexcept {
        const int clampedCount = std::clamp (cachedZoneCount, 1, sliderseq::maxMacroZones);
        return kHeaderH + kTimelineH + kColHeaderH + clampedCount * kRowH + kFooterH + 14;
    }

    void refreshTheme() {
        if (detached) return;
        applyThemeColours();
        repaint();
    }

    void syncFromProcessor (bool force = false) {
        if (detached) return;
        const auto ver = processor.stateVersion();
        const auto snap = processor.snapshot();
        if (trackIdx < 0 || trackIdx >= snap->sequence.trackCount) return;
        const auto& tr = snap->sequence.tracks[static_cast<size_t> (trackIdx)];
        const int editSlot = sliderseq::resolveEditingPatternIndex (tr);
        const float velScale = tr.patterns[static_cast<size_t> (editSlot)].velocityScale;

        if (! force && ver == lastSeenVersion && cachedMacroValue == tr.macroValue
            && cachedZoneCount == tr.macroZoneCount && cachedTrackName == tr.name)
            return;

        lastSeenVersion = ver;
        const bool countChanged = (cachedZoneCount != tr.macroZoneCount);
        cachedTrackName = tr.name;
        cachedMacroValue = std::clamp (tr.macroValue, 0, 100);
        cachedZoneCount = std::clamp (tr.macroZoneCount, 1, sliderseq::maxMacroZones);
        cachedZones = tr.macroZones;
        cachedTrack = tr;
        cachedVelScale = velScale;

        const auto& p = lnf.currentPalette();
        for (int i = 0; i < sliderseq::maxMacroZones; ++i) {
            auto& row = *rows[static_cast<size_t> (i)];
            const bool vis = (i < cachedZoneCount);
            row.setVisible (vis);
            if (vis)
                row.sync (cachedZones[static_cast<size_t> (i)], tr, velScale, macroZoneAccentColour (i, p));
        }

        addZoneBtn.setEnabled (cachedZoneCount < sliderseq::maxMacroZones);
        addZoneBtn.setButtonText ("+ ADD ZONE (" + juce::String (cachedZoneCount) + "/8)");

        if (countChanged || getHeight() != preferredHeight() || getWidth() != kPopoverWidth) {
            setSize (kPopoverWidth, preferredHeight());
            if (onPreferredSizeChanged) onPreferredSizeChanged();
        }
        applyThemeColours();
        resized();
        repaint();
    }

    void resized() override {
        const int w = getWidth();
        const int pad = 8;

        closeBtn.setBounds (w - pad - 24, 5, 24, 24);
        presetBtn.setBounds (closeBtn.getX() - 78, 5, 74, 24);

        const int rowsTop = kHeaderH + kTimelineH + kColHeaderH + 4;
        for (int i = 0; i < cachedZoneCount && i < sliderseq::maxMacroZones; ++i)
            rows[static_cast<size_t> (i)]->setBounds (pad, rowsTop + i * kRowH, w - pad * 2, kRowH - 2);

        const int footerY = getHeight() - kFooterH;
        addZoneBtn.setBounds (pad, footerY + 5, 134, 24);
    }

    void paint (juce::Graphics& g) override {
        const auto& p = lnf.currentPalette();
        const auto b = getLocalBounds().toFloat();
        const auto micro = lnf.fontMicro();

        // Chassis & bezel
        g.setColour (p.chassis);
        g.fillRoundedRectangle (b, 3.0f);
        g.setColour (p.panelWell);
        g.fillRoundedRectangle (b.withHeight (static_cast<float> (kHeaderH)), 3.0f);
        g.fillRect (0, kHeaderH - 4, getWidth(), 4);
        g.setColour (p.hairline);
        g.drawHorizontalLine (kHeaderH, 0.0f, b.getWidth());
        g.drawHorizontalLine (getHeight() - kFooterH, 0.0f, b.getWidth());

        // Header title & live Macro % pill
        g.setFont (lnf.fontControl());
        g.setColour (p.orange);
        const juce::String numTag = juce::String (trackIdx + 1).paddedLeft ('0', 2);
        g.drawText (numTag, 10, 0, 22, kHeaderH, juce::Justification::centredLeft, false);
        g.setColour (p.ink);
        g.drawFittedText (juce::String (cachedTrackName) + "  MACRO", 32, 0, 178, kHeaderH,
                          juce::Justification::centredLeft, 1, 0.85f);

        const juce::Rectangle<int> valPill (214, 7, 62, 20);
        g.setColour (cachedMacroValue > 0 ? p.orangeTint : p.capSurface);
        g.fillRoundedRectangle (valPill.toFloat(), 2.0f);
        g.setColour (cachedMacroValue > 0 ? p.orange : p.controlBorder);
        g.drawRoundedRectangle (valPill.toFloat().reduced (0.5f), 2.0f, 1.0f);
        g.setFont (micro);
        g.setColour (cachedMacroValue > 0 ? p.accentInk : p.mutedInk);
        g.drawText (juce::String (cachedMacroValue) + "%", valPill, juce::Justification::centred, false);

        // Live 0%..100% Multi-Zone Range Timeline (shows deadzones & active range spans)
        paintTimeline (g, timelineBounds());

        // Column micro headers
        const int colY = kHeaderH + kTimelineH + 4;
        g.setFont (micro);
        g.setColour (p.mutedInk);
        g.drawText ("Z", 10, colY, 22, kColHeaderH, juce::Justification::centred, false);
        g.drawText ("DRAG", 32, colY, 26, kColHeaderH, juce::Justification::centred, false);
        g.drawText ("TARGET", 62, colY, 72, kColHeaderH, juce::Justification::centredLeft, false);
        g.drawText ("MACRO RANGE %", 140, colY, 108, kColHeaderH, juce::Justification::centred, false);
        g.drawText ("BASE -> TARGET", 254, colY, 174, kColHeaderH, juce::Justification::centred, false);

        // Footer hint
        const int footerY = getHeight() - kFooterH;
        g.setFont (micro);
        g.setColour (p.mutedInk);
        g.drawFittedText ("DRAG CROSSHAIR ONTO TRACK CONTROLS TO BIND", 150, footerY, getWidth() - 158, kFooterH,
                          juce::Justification::centredRight, 1, 0.85f);

        // Outer border
        g.setColour (p.controlBorder);
        g.drawRoundedRectangle (b.reduced (0.5f), 3.0f, 1.2f);
    }

    void mouseDown (const juce::MouseEvent& e) override {
        const auto tl = timelineBounds();
        if (! tl.contains (e.getPosition())) return;
        const auto plot = timelinePlotArea (tl);
        const int pct = pctForX (e.position.x, plot);

        // Top 14px tick ruler scrubs the track's live Macro knob for instant auditioning!
        if (e.position.y < plot.getY() + 1.0f) {
            tlDragKind = TlDragKind::scrubMacro;
            processor.setHostParamValue (trackIdx, "macro", static_cast<float> (pct), true);
            syncFromProcessor (true);
            return;
        }

        // Hit-test zone bars inside timeline to drag start/end edges directly
        const int zCount = std::clamp (cachedZoneCount, 1, sliderseq::maxMacroZones);
        const float laneH = plot.getHeight() / static_cast<float> (std::max (1, zCount));
        const int zIdx = std::clamp (static_cast<int> ((e.position.y - plot.getY()) / std::max (1.0f, laneH)), 0, zCount - 1);
        const auto& z = cachedZones[static_cast<size_t> (zIdx)];
        const float xStart = xForPct (z.startPct, plot);
        const float xEnd = xForPct (z.endPct, plot);

        tlDragZoneIdx = zIdx;
        tlDragStartSpan = std::max (0, z.endPct - z.startPct);
        tlDragOffsetPct = pct - z.startPct;
        if (std::abs (e.position.x - xStart) <= 7.0f)
            tlDragKind = TlDragKind::zoneStart;
        else if (std::abs (e.position.x - xEnd) <= 7.0f)
            tlDragKind = TlDragKind::zoneEnd;
        else if (e.position.x >= xStart && e.position.x <= xEnd)
            tlDragKind = TlDragKind::zoneBody;
        else
            tlDragKind = TlDragKind::scrubMacro;

        if (tlDragKind == TlDragKind::scrubMacro) {
            processor.setHostParamValue (trackIdx, "macro", static_cast<float> (pct), true);
            syncFromProcessor (true);
        }
    }

    void mouseDrag (const juce::MouseEvent& e) override {
        if (tlDragKind == TlDragKind::none) return;
        const auto plot = timelinePlotArea (timelineBounds());
        const int pct = pctForX (e.position.x, plot);
        if (tlDragKind == TlDragKind::scrubMacro) {
            processor.setHostParamValue (trackIdx, "macro", static_cast<float> (pct), false);
            syncFromProcessor (true);
            return;
        }
        if (tlDragZoneIdx < 0 || tlDragZoneIdx >= cachedZoneCount) return;
        auto nextZones = cachedZones;
        auto& z = nextZones[static_cast<size_t> (tlDragZoneIdx)];
        if (tlDragKind == TlDragKind::zoneStart) {
            z.startPct = std::clamp (pct, 0, z.endPct);
        } else if (tlDragKind == TlDragKind::zoneEnd) {
            z.endPct = std::clamp (pct, z.startPct, 100);
        } else if (tlDragKind == TlDragKind::zoneBody) {
            const int s = std::clamp (pct - tlDragOffsetPct, 0, 100 - tlDragStartSpan);
            z.startPct = s;
            z.endPct = std::clamp (s + tlDragStartSpan, s, 100);
        }
        commitZones (nextZones, cachedZoneCount, "Resize Macro Zone");
    }

    void mouseUp (const juce::MouseEvent&) override {
        tlDragKind = TlDragKind::none;
        tlDragZoneIdx = -1;
    }

private:
    enum class TlDragKind { none, scrubMacro, zoneStart, zoneEnd, zoneBody };

    struct ZoneRowControls final : public juce::Component {
        std::function<void()> onTargetClick;
        std::function<void(int)> onStartChanged;
        std::function<void(int)> onEndChanged;
        std::function<void(int)> onTargetValueChanged;
        std::function<void()> onDeleteClick;

        ZoneRowControls (slidertheme::ThemeLookAndFeel& lnfIn, int trackIdxIn, int zoneIdxIn)
            : lnf (lnfIn), zoneIdx (zoneIdxIn), dragBadge (lnfIn, trackIdxIn, zoneIdxIn),
              delBtn (glyphs::Kind::trash, "Remove Macro Zone") {
            setWantsKeyboardFocus (false);
            setMouseClickGrabsKeyboardFocus (false);

            dragBadge.setTooltip ("Drag onto VEL / DEPTH / SWG / GATE / LOOP / RATE / VEL % / SLOT on this track to bind Zone " + juce::String (zoneIdxIn + 1));
            addAndMakeVisible (dragBadge);

            targetBtn.getProperties().set ("style", "command");
            targetBtn.getProperties().set ("dropdown", true);
            targetBtn.getProperties().set ("alignLeft", true);
            targetBtn.setTooltip ("Choose target parameter for Zone " + juce::String (zoneIdxIn + 1));
            targetBtn.onClick = [this] { if (onTargetClick) onTargetClick(); };
            addAndMakeVisible (targetBtn);

            auto setupPctBox = [] (ControlSlider& box, const juce::String& tip) {
                box.setSliderStyle (juce::Slider::LinearBarVertical);
                box.setSliderSnapsToMousePosition (false);
                box.setRange (0, 100, 1);
                box.setVelocityBasedMode (false);
                box.setMouseDragSensitivity (140);
                box.textFromValueFunction = [] (double v) { return juce::String (std::clamp (static_cast<int> (std::lround (v)), 0, 100)) + "%"; };
                box.valueFromTextFunction = [] (const juce::String& t) { return static_cast<double> (std::clamp (t.retainCharacters ("0123456789").getIntValue(), 0, 100)); };
                box.setTooltip (tip);
            };
            setupPctBox (startBox, "Zone start % (Macro values below this are a deadzone for this zone)");
            setupPctBox (endBox, "Zone end % (Macro values above this hold at the target value)");
            startBox.onValueChange = [this] {
                if (! syncing && onStartChanged)
                    onStartChanged (static_cast<int> (std::lround (startBox.getValue())));
            };
            endBox.onValueChange = [this] {
                if (! syncing && onEndChanged)
                    onEndChanged (static_cast<int> (std::lround (endBox.getValue())));
            };
            addAndMakeVisible (startBox);
            addAndMakeVisible (endBox);

            targetValBox.setSliderStyle (juce::Slider::LinearBarVertical);
            targetValBox.setSliderSnapsToMousePosition (false);
            targetValBox.setVelocityBasedMode (false);
            targetValBox.setMouseDragSensitivity (160);
            targetValBox.setTooltip ("Single-direction unipolar destination value reached at Zone End %");
            targetValBox.onValueChange = [this] {
                if (! syncing && onTargetValueChanged)
                    onTargetValueChanged (static_cast<int> (std::lround (targetValBox.getValue())));
            };
            addAndMakeVisible (targetValBox);

            delBtn.setTooltip ("Remove this Macro zone");
            delBtn.onClick = [this] { if (onDeleteClick) onDeleteClick(); };
            addAndMakeVisible (delBtn);

            disableKeyboardFocusTree (*this);
        }

        void sync (const sliderseq::MacroZone& z, const sliderseq::Track& track, float velScale, juce::Colour accent) {
            syncing = true;
            curZone = z;
            zoneAccent = accent;
            baseText = formatMacroBaseValue (z.target, track, velScale);
            const auto& p = lnf.currentPalette();

            dragBadge.setAccentColour (accent);
            targetBtn.setButtonText (sliderseq::macroTargetShortLabel (z.target));
            targetBtn.setColour (juce::TextButton::textColourOffId,
                                 z.target == sliderseq::MacroTarget::none ? p.mutedInk : p.ink);

            if (! startBox.isBeingEdited()) startBox.setValue (z.startPct, juce::dontSendNotification);
            if (! endBox.isBeingEdited()) endBox.setValue (z.endPct, juce::dontSendNotification);

            const bool hasTarget = (z.target != sliderseq::MacroTarget::none);
            const int minV = (z.target == sliderseq::MacroTarget::slot)
                ? sliderseq::trackMinSlot (track.bottomMode)
                : sliderseq::macroTargetMin (z.target);
            const int maxV = (z.target == sliderseq::MacroTarget::slot)
                ? sliderseq::trackMaxSlot (track.activeZones, track.topMode)
                : sliderseq::macroTargetMax (z.target);
            targetValBox.setEnabled (hasTarget);
            targetValBox.setRange (minV, std::max (minV + 1, maxV), 1);
            const auto tgt = z.target;
            const int zonesForFmt = track.activeZones;
            const auto botForFmt = track.bottomMode;
            const auto topForFmt = track.topMode;
            targetValBox.textFromValueFunction = [tgt, zonesForFmt, botForFmt, topForFmt] (double v) {
                const int iv = static_cast<int> (std::lround (v));
                if (tgt == sliderseq::MacroTarget::slot)
                    return formatMacroSlotTargetValue (iv, zonesForFmt, botForFmt, topForFmt);
                return formatMacroTargetValue (tgt, iv);
            };
            targetValBox.valueFromTextFunction = [this, tgt, minV, maxV] (const juce::String& text) {
                const auto up = text.trim().removeCharacters (" ").toUpperCase();
                if (tgt == sliderseq::MacroTarget::loopSteps && (up == "OFF" || up.isEmpty()))
                    return 0.0;
                if (tgt == sliderseq::MacroTarget::rate) {
                    for (size_t i = 0; i < sliderseq::kStandardRateLabels.size(); ++i)
                        if (up == juce::String (sliderseq::kStandardRateLabels[i]).toUpperCase())
                            return static_cast<double> (i);
                }
                if (tgt == sliderseq::MacroTarget::gate) {
                    for (size_t i = 0; i < sliderseq::kMacroGateShortLabels.size(); ++i) {
                        const auto lbl = juce::String (sliderseq::kMacroGateShortLabels[i]).toUpperCase();
                        if (up == lbl || (lbl.startsWith ("1/") && up == lbl.substring (2)))
                            return static_cast<double> (i);
                    }
                    return targetValBox.getValue();
                }
                if (tgt == sliderseq::MacroTarget::slot) {
                    if (up == "T" || up == "TOP" || up.startsWith ("T:"))
                        return static_cast<double> (maxV);
                    if (up == "BOT" || up == "0BOT" || up == "EMPTY" || up.startsWith ("0:"))
                        return static_cast<double> (minV);
                }
                const auto digits = text.retainCharacters ("0123456789");
                if (digits.isEmpty()) return targetValBox.getValue();
                return static_cast<double> (std::clamp (digits.getIntValue(), minV, maxV));
            };
            if (! targetValBox.isBeingEdited())
                targetValBox.setValue (std::clamp (z.targetValue, minV, maxV), juce::dontSendNotification);
            targetValBox.updateText();

            for (auto* box : { &startBox, &endBox, &targetValBox }) {
                box->applyThemeColourSafe (juce::Slider::trackColourId, juce::Colours::transparentBlack);
                box->applyThemeColourSafe (juce::Slider::backgroundColourId, p.panelWell);
                box->applyThemeColourSafe (juce::Slider::textBoxTextColourId,
                                           (box == &targetValBox && ! hasTarget) ? p.mutedInk : p.ink);
                box->applyThemeColourSafe (juce::Slider::textBoxBackgroundColourId, p.panelWell);
                box->applyThemeColourSafe (juce::Slider::textBoxOutlineColourId, p.controlBorder);
            }
            delBtn.setColour (juce::TextButton::textColourOffId, p.mutedInk);
            syncing = false;
            repaint();
        }

        void resized() override {
            const int h = getHeight();
            const int y = 2;
            const int ch = h - 4;
            dragBadge.setBounds (24, y, 24, ch);
            targetBtn.setBounds (52, y, 74, ch);
            startBox.setBounds (132, y, 44, ch);
            endBox.setBounds (188, y, 44, ch);
            targetValBox.setBounds (312, y, 108, ch);
            delBtn.setBounds (getWidth() - 24, y, 24, ch);
        }

        void paint (juce::Graphics& g) override {
            const auto& p = lnf.currentPalette();
            const auto b = getLocalBounds().toFloat();
            const auto micro = lnf.fontMicro();

            g.setColour (p.panelWell.withAlpha (0.45f));
            g.fillRoundedRectangle (b, 2.0f);

            // Zone number badge + accent dot
            g.setColour (curZone.target == sliderseq::MacroTarget::none ? p.mutedInk : zoneAccent);
            g.fillEllipse (3.0f, b.getCentreY() - 2.5f, 5.0f, 5.0f);
            g.setFont (micro);
            g.setColour (p.ink);
            g.drawText (juce::String (zoneIdx + 1), 10, 0, 12, getHeight(), juce::Justification::centredLeft, false);

            // Range separator
            g.setColour (p.mutedInk);
            g.drawText ("-", 176, 0, 12, getHeight(), juce::Justification::centred, false);

            // Live Base -> Target vector arrow
            g.drawFittedText (baseText, 240, 0, 48, getHeight(), juce::Justification::centredRight, 1, 0.90f);
            {
                const float ax0 = 294.0f;
                const float ax1 = 306.0f;
                const float ay = b.getCentreY();
                juce::Path arr;
                arr.startNewSubPath (ax0, ay);
                arr.lineTo (ax1, ay);
                arr.startNewSubPath (ax1 - 3.5f, ay - 3.0f);
                arr.lineTo (ax1, ay);
                arr.lineTo (ax1 - 3.5f, ay + 3.0f);
                g.strokePath (arr, juce::PathStrokeType (1.2f, juce::PathStrokeType::mitered, juce::PathStrokeType::rounded));
            }
        }

        slidertheme::ThemeLookAndFeel& lnf;
        int zoneIdx = 0;
        bool syncing = false;
        sliderseq::MacroZone curZone {};
        juce::Colour zoneAccent;
        juce::String baseText { "--" };
        MacroDragBadge dragBadge;
        ControlButton targetBtn;
        GlyphButton delBtn;
        ControlSlider startBox, endBox, targetValBox;
    };

    juce::Rectangle<int> timelineBounds() const noexcept {
        return { 8, kHeaderH + 4, getWidth() - 16, kTimelineH - 4 };
    }

    static juce::Rectangle<float> timelinePlotArea (juce::Rectangle<int> tl) noexcept {
        return tl.toFloat().withTrimmedLeft (8.0f).withTrimmedRight (8.0f).withTrimmedTop (14.0f).withTrimmedBottom (4.0f);
    }

    static float xForPct (int pct, juce::Rectangle<float> plot) noexcept {
        return plot.getX() + (std::clamp (pct, 0, 100) / 100.0f) * plot.getWidth();
    }

    static int pctForX (float x, juce::Rectangle<float> plot) noexcept {
        if (plot.getWidth() <= 1.0f) return 0;
        const float norm = std::clamp ((x - plot.getX()) / plot.getWidth(), 0.0f, 1.0f);
        return std::clamp (static_cast<int> (std::lround (norm * 100.0f)), 0, 100);
    }

    void paintTimeline (juce::Graphics& g, juce::Rectangle<int> tl) const {
        const auto& p = lnf.currentPalette();
        const auto tlf = tl.toFloat();
        g.setColour (p.scopeBg);
        g.fillRoundedRectangle (tlf, 2.0f);
        g.setColour (p.lcdBezel);
        g.drawRoundedRectangle (tlf.reduced (0.5f), 2.0f, 1.0f);

        const auto plot = timelinePlotArea (tl);
        const auto micro = lnf.fontMicro();
        g.setFont (micro);

        // 0 / 25 / 50 / 75 / 100 vertical grid & labels
        for (int tick : { 0, 25, 50, 75, 100 }) {
            const float tx = xForPct (tick, plot);
            g.setColour (p.scopeGrid);
            g.drawVerticalLine (static_cast<int> (std::round (tx)), plot.getY(), plot.getBottom());
            g.setColour (p.scopeTrace);
            const auto just = tick == 0 ? juce::Justification::centredLeft
                            : (tick == 100 ? juce::Justification::centredRight : juce::Justification::centred);
            const float lx = tick == 0 ? tx : (tick == 100 ? tx - 28.0f : tx - 14.0f);
            g.drawText (juce::String (tick) + "%", static_cast<int> (lx), tl.getY() + 1, 28, 12, just, false);
        }

        // Render each zone bar (deadzones outside [start, end] remain recessed/dark)
        const int zCount = std::clamp (cachedZoneCount, 1, sliderseq::maxMacroZones);
        const float gap = zCount >= 5 ? 1.5f : 2.5f;
        const float laneH = std::max (3.0f, (plot.getHeight() - gap * static_cast<float> (zCount - 1)) / static_cast<float> (zCount));
        for (int i = 0; i < zCount; ++i) {
            const auto& z = cachedZones[static_cast<size_t> (i)];
            const float ly = plot.getY() + static_cast<float> (i) * (laneH + gap);
            const float x1 = xForPct (z.startPct, plot);
            const float x2 = std::max (x1 + 3.0f, xForPct (z.endPct, plot));
            const bool bound = (z.target != sliderseq::MacroTarget::none);
            const auto col = bound ? macroZoneAccentColour (i, p) : p.mutedInk;
            const double prog = bound ? sliderseq::evaluateMacroZoneProgress (z, cachedMacroValue) : 0.0;

            // Dim full-width track rail so deadzones are visually legible
            g.setColour (p.scopeGrid.withAlpha (0.45f));
            g.fillRoundedRectangle (plot.getX(), ly, plot.getWidth(), laneH, 1.0f);

            // Active zone span
            g.setColour (col.withAlpha (bound ? (prog > 0.0 ? 0.36f : 0.22f) : 0.14f));
            g.fillRoundedRectangle (x1, ly, x2 - x1, laneH, 1.5f);
            if (bound && prog > 0.0) {
                const float fillW = std::max (2.0f, static_cast<float> (prog) * (x2 - x1));
                g.setColour (col.withAlpha (0.85f));
                g.fillRoundedRectangle (x1, ly, fillW, laneH, 1.5f);
            }
            g.setColour (col.withAlpha (bound ? 0.90f : 0.45f));
            g.drawRoundedRectangle (x1, ly, x2 - x1, laneH, 1.5f, 1.0f);

            if (laneH >= 10.0f && (x2 - x1) >= 42.0f) {
                g.setColour (p.ink.withAlpha (0.90f));
                g.drawFittedText ("Z" + juce::String (i + 1) + " " + sliderseq::macroTargetShortLabel (z.target),
                                  static_cast<int> (x1 + 3.0f), static_cast<int> (ly),
                                  static_cast<int> (x2 - x1 - 6.0f), static_cast<int> (laneH),
                                  juce::Justification::centredLeft, 1, 0.78f);
            }
        }

        // Live Macro value playhead needle
        const float needleX = xForPct (cachedMacroValue, plot);
        g.setColour (cachedMacroValue > 0 ? p.orange : p.ink.withAlpha (0.55f));
        g.drawLine (needleX, plot.getY() - 1.0f, needleX, plot.getBottom() + 1.0f, 1.8f);
    }

    void applyThemeColours() {
        const auto& p = lnf.currentPalette();
        presetBtn.setColour (juce::TextButton::textColourOffId, p.ink);
        closeBtn.setColour (juce::TextButton::textColourOffId, p.mutedInk);
        addZoneBtn.setColour (juce::TextButton::textColourOffId,
                              cachedZoneCount < sliderseq::maxMacroZones ? p.ink : p.mutedInk);
    }

    void commitZones (const std::array<sliderseq::MacroZone, sliderseq::maxMacroZones>& nextZones,
                      int nextCount, const std::string& desc) {
        processor.setTrackMacroZones (trackIdx, nextZones, nextCount, desc);
        syncFromProcessor (true);
        if (onZonesChanged) onZonesChanged();
    }

    void addZone() {
        if (cachedZoneCount >= sliderseq::maxMacroZones) return;
        auto nextZones = cachedZones;
        const int idx = cachedZoneCount;
        const auto& prev = cachedZones[static_cast<size_t> (idx - 1)];
        const int nextStart = (prev.endPct < 100) ? prev.endPct : 0;
        nextZones[static_cast<size_t> (idx)] = { nextStart, 100, sliderseq::MacroTarget::none, 0 };
        commitZones (nextZones, cachedZoneCount + 1, "Add Macro Zone");
    }

    void deleteZone (int zIdx) {
        if (zIdx < 0 || zIdx >= cachedZoneCount) return;
        auto nextZones = cachedZones;
        if (cachedZoneCount <= 1) {
            nextZones = sliderseq::makeDefaultMacroZones();
            commitZones (nextZones, 1, "Reset Macro Zone");
            return;
        }
        for (int i = zIdx; i < cachedZoneCount - 1; ++i)
            nextZones[static_cast<size_t> (i)] = nextZones[static_cast<size_t> (i + 1)];
        nextZones[static_cast<size_t> (cachedZoneCount - 1)] = { 0, 100, sliderseq::MacroTarget::none, 0 };
        commitZones (nextZones, cachedZoneCount - 1, "Remove Macro Zone");
    }

    void updateZoneStart (int zIdx, int newStart) {
        if (zIdx < 0 || zIdx >= cachedZoneCount) return;
        auto nextZones = cachedZones;
        auto& z = nextZones[static_cast<size_t> (zIdx)];
        z.startPct = std::clamp (newStart, 0, 100);
        if (z.endPct < z.startPct) z.endPct = z.startPct;
        commitZones (nextZones, cachedZoneCount, "Edit Macro Zone Start");
    }

    void updateZoneEnd (int zIdx, int newEnd) {
        if (zIdx < 0 || zIdx >= cachedZoneCount) return;
        auto nextZones = cachedZones;
        auto& z = nextZones[static_cast<size_t> (zIdx)];
        z.endPct = std::clamp (newEnd, 0, 100);
        if (z.startPct > z.endPct) z.startPct = z.endPct;
        commitZones (nextZones, cachedZoneCount, "Edit Macro Zone End");
    }

    void updateZoneTargetValue (int zIdx, int newVal) {
        if (zIdx < 0 || zIdx >= cachedZoneCount) return;
        auto nextZones = cachedZones;
        auto& z = nextZones[static_cast<size_t> (zIdx)];
        z.targetValue = sliderseq::clampMacroTargetValue (z.target, newVal);
        commitZones (nextZones, cachedZoneCount, "Edit Macro Target Value");
    }

    void showTargetMenuForZone (int zIdx) {
        if (zIdx < 0 || zIdx >= cachedZoneCount) return;
        juce::PopupMenu m;
        const auto cur = cachedZones[static_cast<size_t> (zIdx)].target;
        m.addItem (1, sliderseq::macroTargetMenuLabel (sliderseq::MacroTarget::none), true, cur == sliderseq::MacroTarget::none);
        m.addSeparator();
        for (int t = 1; t <= static_cast<int> (sliderseq::MacroTarget::slot); ++t) {
            const auto mt = static_cast<sliderseq::MacroTarget> (t);
            m.addItem (t + 1, sliderseq::macroTargetMenuLabel (mt), true, cur == mt);
        }
        m.addSeparator();
        for (int t = static_cast<int> (sliderseq::MacroTarget::densityUp); t < static_cast<int> (sliderseq::MacroTarget::count); ++t) {
            const auto mt = static_cast<sliderseq::MacroTarget> (t);
            m.addItem (t + 1, sliderseq::macroTargetMenuLabel (mt), true, cur == mt);
        }
        m.setLookAndFeel (&lnf);
        juce::Component::SafePointer<MacroEditorPopover> safe (this);
        m.showMenuAsync (juce::PopupMenu::Options().withTargetComponent (&rows[static_cast<size_t> (zIdx)]->targetBtn),
                         [safe, zIdx] (int res) {
            if (safe == nullptr || safe->detached || res <= 0) return;
            const auto nextTarget = sliderseq::clampMacroTarget (res - 1);
            auto nextZones = safe->cachedZones;
            auto& z = nextZones[static_cast<size_t> (zIdx)];
            if (z.target != nextTarget) {
                z.target = nextTarget;
                z.targetValue = sliderseq::defaultMacroTargetValueForTrack (nextTarget, safe->cachedTrack, safe->cachedVelScale);
            }
            safe->commitZones (nextZones, safe->cachedZoneCount, "Bind Macro Target");
        });
    }

    void showPresetMenu() {
        juce::PopupMenu m;
        m.addItem (1, "Empty (1 Zone 0-100%)");
        m.addSeparator();
        m.addItem (2, "Build Up (5 Zones: VEL / DEPTH / LOOP / RATE / GATE)");
        m.addItem (3, "Roll / Stutter (2 Zones: LOOP -> 1 / RATE 2x)");
        m.addItem (4, "Density + (Ghost & Ratchet)");
        m.addItem (5, "Density - (Musical Thinning)");
        m.addItem (6, "Humanize (Loose Feel)");
        m.addItem (7, "Tighten (Machine Precision)");
        m.setLookAndFeel (&lnf);
        juce::Component::SafePointer<MacroEditorPopover> safe (this);
        m.showMenuAsync (juce::PopupMenu::Options().withTargetComponent (&presetBtn), [safe] (int res) {
            if (safe == nullptr || safe->detached || res <= 0) return;
            struct Entry { sliderseq::MacroZonePreset p; const char* name; };
            static constexpr std::array<Entry, 7> entries {{
                { sliderseq::MacroZonePreset::empty, "Reset Macro Zones" },
                { sliderseq::MacroZonePreset::build, "Load Build Up Macro" },
                { sliderseq::MacroZonePreset::roll, "Load Roll Macro" },
                { sliderseq::MacroZonePreset::densityUp, "Load Density+ Macro" },
                { sliderseq::MacroZonePreset::densityDn, "Load Density- Macro" },
                { sliderseq::MacroZonePreset::humanize, "Load Humanize Macro" },
                { sliderseq::MacroZonePreset::tighten, "Load Tighten Macro" }
            }};
            const auto& e = entries[static_cast<size_t> (std::clamp (res - 1, 0, 6))];
            safe->processor.applyTrackMacroPreset (safe->trackIdx, e.p, e.name);
            safe->syncFromProcessor (true);
            if (safe->onZonesChanged) safe->onZonesChanged();
        });
    }

    void timerCallback() override {
        syncFromProcessor (false);
    }

    SliderRhythmMidiProcessor& processor;
    slidertheme::ThemeLookAndFeel& lnf;
    int trackIdx = 0;
    bool detached = false;
    uint64_t lastSeenVersion = 0;
    std::string cachedTrackName;
    int cachedMacroValue = 0;
    int cachedZoneCount = 1;
    std::array<sliderseq::MacroZone, sliderseq::maxMacroZones> cachedZones = sliderseq::makeDefaultMacroZones();
    sliderseq::Track cachedTrack {};
    float cachedVelScale = 1.0f;

    TlDragKind tlDragKind = TlDragKind::none;
    int tlDragZoneIdx = -1;
    int tlDragStartSpan = 0;
    int tlDragOffsetPct = 0;

    ControlButton presetBtn, addZoneBtn;
    GlyphButton closeBtn;
    std::array<std::unique_ptr<ZoneRowControls>, sliderseq::maxMacroZones> rows;
};

} // namespace sliderui
