#pragma once

#include "../ThemePalette.h"
#include "../PluginProcessor.h"
#include "Controls.h"
#include <juce_gui_basics/juce_gui_basics.h>
#include <algorithm>
#include <array>
#include <cmath>
#include <functional>

namespace sliderui {

// Pure Horizontal Left-to-Right Velocity-Bar Step Grid:
// - Strictly horizontal reading (NEVER folded into 4x4 vertical calendars!):
//     * 12 steps (1/8T): 1 row x 12 (grouped 3+3+3+3)
//     * 16 steps (1/16): 1 row x 16 (grouped 4+4+4+4)
//     * 24 steps (1/16T): 2 rows x 12 (grouped 3+3+3+3)
//     * 32 steps (1/32): 2 rows x 16 (grouped 4+4+4+4)
//     * 48 steps (1/32T): 4 rows x 12 (grouped 3+3+3+3, 1 beat per row!)
//     * 64 steps (1/64): 4 rows x 16 (grouped 4+4+4+4)
// - Mirrors SequencerEngine's exact loop-step iteration, ROLL offset/phase, DENSITY thinning/ghosts/ratchets,
//   and -> LOOP expansion so what you see matches what the audio thread plays 1:1.
class StepGrid final : public juce::Component {
public:
    std::function<bool()> canStartGesture;
    std::function<void()> onDragBegin;
    std::function<void(int stepIndex, bool newState)> onStepChanged;
    std::function<void()> onDragEnd;
    std::function<void()> onRightClick;

    StepGrid() {
        setWantsKeyboardFocus (false);
        setMouseClickGrabsKeyboardFocus (false);
    }

    bool keyPressed (const juce::KeyPress&) override { return false; }

    void setPatternData (const sliderseq::Track& track, int editSlotIdx, int activePlayheadStep,
                         bool audible, const slidertheme::ThemePalette& palette, float scale = 1.0f,
                         const juce::String& parkedBadgeIn = {}) {
        const int sIdx = std::clamp (editSlotIdx, 0, sliderseq::slotsPerTrack - 1);
        const auto& pat = track.patterns[static_cast<size_t> (sIdx)];
        const auto eff = sliderseq::computeEffectiveTrackForPattern (track, pat);

        gridSize = std::clamp (pat.grid, 1, 64);
        subdivision = std::clamp (pat.subdivision, 1, 64);
        baseLen = sliderseq::effectivePatternLength (pat.length, gridSize, track.loopStepsOverride);
        activeLen = sliderseq::effectivePatternLength (pat.length, gridSize, eff.loopStepsOverride);
        loopOverride = eff.loopStepsOverride;
        macroShortened = eff.macroShortened;
        playheadStep = activePlayheadStep;
        outputAudible = audible && parkedBadgeIn.isEmpty();
        parkedBadge = parkedBadgeIn;
        pal = palette;
        uiScale = scale;
        steps = pat.steps;

        stepInActiveLoop.fill (false);
        stepFires.fill (false);
        stepThinned.fill (false);
        ghostHits.fill (false);
        ratchetCounts.fill (0);
        envelopeVelNorm.fill (0.65f);
        stepVelNorm.fill (0.65f);

        const double stepTicks = pat.stepTicks();
        const double period = std::max (1.0, activeLen * stepTicks);

        // Mirror SequencerEngine::renderOnsetsInto exactly: iterate loopStep in [0, activeLen),
        // map via resolveEffectiveSourceStep, and compute phase/envelope/macro from loopStep!
        for (int loopStep = 0; loopStep < activeLen; ++loopStep) {
            const int src = sliderseq::resolveEffectiveSourceStep (loopStep, baseLen, activeLen, eff);
            if (src < 0 || src >= gridSize) continue;
            const size_t u = static_cast<size_t> (src);
            const double phase = static_cast<double> (loopStep) * stepTicks;
            const int envVel = sliderseq::computeFinalStepVelocity (
                eff.velocity, track.modShape, eff.modAmount, track.midiNote, phase, period, pat.velocityScale, 1.0f);
            const auto eval = sliderseq::evaluateMacroStep (pat.steps[u], loopStep, std::max (1, activeLen),
                                                            stepTicks, track.midiNote, eff.densityDelta);
            const int finalVel = sliderseq::computeFinalStepVelocity (
                eff.velocity, track.modShape, eff.modAmount, track.midiNote, phase, period,
                pat.velocityScale, eval.velocityFactor);

            if (! stepInActiveLoop[u] || eval.fires) {
                stepInActiveLoop[u] = true;
                envelopeVelNorm[u] = std::clamp (static_cast<float> (envVel) / 127.0f, 0.10f, 1.0f);
                stepVelNorm[u] = std::clamp (static_cast<float> (finalVel) / 127.0f, 0.14f, 1.0f);
                stepFires[u] = eval.fires;
                stepThinned[u] = eval.isThinned;
                ghostHits[u] = eval.isGhost;
                if (eval.ratchetCount > 1)
                    ratchetCounts[u] = static_cast<uint8_t> (eval.ratchetCount);
            }
        }

        focusedStep = std::clamp (focusedStep, 0, gridSize - 1);
        repaint();
    }

    void setPlayheadOnly (int activePlayheadStep) {
        if (playheadStep == activePlayheadStep) return;
        const int prev = playheadStep;
        playheadStep = activePlayheadStep;
        if (prev >= 0 && prev < gridSize) repaint (padRect (prev).expanded (3.0f).getSmallestIntegerContainer());
        if (playheadStep >= 0 && playheadStep < gridSize) repaint (padRect (playheadStep).expanded (3.0f).getSmallestIntegerContainer());
    }

    int getColumns() const noexcept {
        if (gridSize <= 16) return std::max (1, gridSize);
        if (isTripletSubdivision (subdivision)) return 12;
        return 16;
    }

    int getBeatDiv() const noexcept {
        return isTripletSubdivision (subdivision) ? 3 : 4;
    }

    int getRows() const noexcept {
        const int cols = getColumns();
        return std::max (1, (gridSize + cols - 1) / cols);
    }

    // Read-only introspection helpers for automated engine-parity tests.
    bool isStepInActiveLoop (int i) const noexcept { return i >= 0 && i < 64 && stepInActiveLoop[static_cast<size_t> (i)]; }
    bool isStepFiring (int i) const noexcept { return i >= 0 && i < 64 && stepFires[static_cast<size_t> (i)]; }
    bool isStepThinned (int i) const noexcept { return i >= 0 && i < 64 && stepThinned[static_cast<size_t> (i)]; }
    float getStepVelNorm (int i) const noexcept { return (i >= 0 && i < 64) ? stepVelNorm[static_cast<size_t> (i)] : 0.0f; }

    juce::Rectangle<float> padRect (int stepIndex) const noexcept {
        const int cols = getColumns();
        const int beatDiv = getBeatDiv();
        const int rows = getRows();

        const float headerH = (rows == 1 && getHeight() >= 48) ? 13.0f : 2.0f;
        const float padX = 2.0f;
        const float padGapX = cols <= 12 ? 2.0f : 1.5f;
        const float padGapY = rows <= 2 ? 3.0f : (rows <= 4 ? 2.0f : 1.0f);
        const float beatExtraGap = (cols > beatDiv) ? (cols <= 12 ? 3.5f : 3.0f) : 0.0f;
        const int numBeatGaps = (cols > beatDiv) ? std::max (0, (cols - 1) / beatDiv) : 0;

        const float availW = std::max (36.0f, static_cast<float> (getWidth()) - padX * 2.0f);
        const float availH = std::max (16.0f, static_cast<float> (getHeight()) - headerH - 2.0f);
        const float padW = std::max (4.0f, (availW - (cols - 1) * padGapX - numBeatGaps * beatExtraGap) / static_cast<float> (cols));
        const float maxRowH = rows == 1 ? 88.0f : (rows == 2 ? 42.0f : 28.0f);
        const float rawRowH = (availH - (rows - 1) * padGapY) / static_cast<float> (rows);
        const float padH = std::min (maxRowH, std::max (6.0f, rawRowH));

        const float totalW = cols * padW + (cols - 1) * padGapX + numBeatGaps * beatExtraGap;
        const float totalH = rows * padH + (rows - 1) * padGapY;
        const float startX = padX + std::max (0.0f, (availW - totalW) * 0.5f);
        const float startY = headerH + std::max (0.0f, (availH - totalH) * 0.5f);

        const int col = stepIndex % cols;
        const int row = stepIndex / cols;
        const int beatGroup = (cols > beatDiv) ? (col / beatDiv) : 0;
        const float x = startX + col * (padW + padGapX) + beatGroup * beatExtraGap;
        const float y = startY + row * (padH + padGapY);
        return { x, y, padW, padH };
    }

    int hitTestStep (juce::Point<float> pt) const noexcept {
        for (int i = 0; i < gridSize; ++i) {
            if (padRect (i).expanded (1.0f, 1.0f).contains (pt))
                return i;
        }
        return -1;
    }

    void mouseDown (const juce::MouseEvent& event) override {
        if (event.mods.isPopupMenu()) {
            if (onRightClick) onRightClick();
            return;
        }
        if (! event.mods.isLeftButtonDown()) return;
        if (canStartGesture && ! canStartGesture()) return;
        const int idx = hitTestStep (event.position);
        if (idx < 0 || idx >= gridSize) return;
        focusedStep = idx;
        dragPaintValue = ! steps[static_cast<size_t> (idx)];
        dragging = true;
        lastDraggedStep = idx;
        if (onDragBegin) onDragBegin();
        steps[static_cast<size_t> (idx)] = dragPaintValue;
        repaint();
        if (onStepChanged) onStepChanged (idx, dragPaintValue);
    }

    void mouseDrag (const juce::MouseEvent& event) override {
        if (! dragging) return;
        const int idx = hitTestStep (event.position);
        if (idx < 0 || idx >= gridSize || idx == lastDraggedStep) return;
        // Fill intermediate steps along the same row if the user drags swiftly across narrow bars.
        const int cols = getColumns();
        const int prevRow = lastDraggedStep / cols;
        const int curRow = idx / cols;
        if (lastDraggedStep >= 0 && prevRow == curRow && std::abs (idx - lastDraggedStep) > 1) {
            const int dir = idx > lastDraggedStep ? 1 : -1;
            for (int s = lastDraggedStep + dir; s != idx; s += dir) {
                if (steps[static_cast<size_t> (s)] != dragPaintValue) {
                    steps[static_cast<size_t> (s)] = dragPaintValue;
                    if (onStepChanged) onStepChanged (s, dragPaintValue);
                }
            }
        }
        focusedStep = idx;
        lastDraggedStep = idx;
        if (steps[static_cast<size_t> (idx)] != dragPaintValue) {
            steps[static_cast<size_t> (idx)] = dragPaintValue;
            if (onStepChanged) onStepChanged (idx, dragPaintValue);
        }
        repaint();
    }

    void mouseUp (const juce::MouseEvent&) override {
        if (dragging) {
            dragging = false;
            lastDraggedStep = -1;
            if (onDragEnd) onDragEnd();
        }
    }

    void paint (juce::Graphics& g) override {
        const int cols = getColumns();
        const int beatDiv = getBeatDiv();
        const int rows = getRows();

        // Single-row beat markers (1, 5, 9, 13 or 1, 4, 7, 10) right above each beat group!
        if (rows == 1 && getHeight() >= 48) {
            const auto* lnf = dynamic_cast<const slidertheme::ThemeLookAndFeel*> (&getLookAndFeel());
            const auto microFont = slidertheme::resolveFontMicro (lnf, uiScale);
            g.setFont (microFont);
            const juce::String rightBadge = parkedBadge.isNotEmpty()
                ? parkedBadge
                : (loopOverride > 0 ? ("LOOP " + juce::String (loopOverride)) : juce::String {});
            const float badgeW = rightBadge.isNotEmpty()
                ? (juce::GlyphArrangement::getStringWidth (microFont, rightBadge) + 6.0f)
                : 0.0f;
            const float badgeLeftX = rightBadge.isNotEmpty()
                ? (static_cast<float> (getWidth()) - badgeW - 4.0f)
                : static_cast<float> (getWidth());

            for (int c = 0; c < cols; c += beatDiv) {
                const auto r = padRect (c);
                if (r.getX() + 14.0f >= badgeLeftX)
                    continue;
                g.setColour (c == 0 ? pal.ink : pal.mutedInk);
                g.drawText (juce::String (c + 1), static_cast<int> (r.getX()), 0, 20, 12,
                            juce::Justification::centredLeft, false);
            }
            if (parkedBadge.isNotEmpty()) {
                g.setColour (pal.mutedInk);
                g.drawText (parkedBadge, 0, 0, getWidth() - 2, 12, juce::Justification::centredRight, true);
            } else if (loopOverride > 0) {
                g.setColour (pal.cyan);
                g.drawText ("LOOP " + juce::String (loopOverride), 0, 0, getWidth() - 2, 12,
                            juce::Justification::centredRight, false);
            }
        }

        for (int i = 0; i < gridSize; ++i) {
            const size_t u = static_cast<size_t> (i);
            const auto bounds = padRect (i);
            const bool active = steps[u];
            const bool inLoop = stepInActiveLoop[u];
            const bool fires = stepFires[u];
            const bool thinned = stepThinned[u];
            const bool isGhost = ghostHits[u];
            const uint8_t ratchet = ratchetCounts[u];

            const bool downbeat = (i % beatDiv == 0);
            const float envNorm = envelopeVelNorm[u];
            const float velNorm = stepVelNorm[u];

            // Recessed vertical slot background
            const auto slotBg = inLoop
                ? (downbeat ? pal.scopeBg : pal.panelWell)
                : pal.chassis;
            g.setColour (slotBg);
            g.fillRoundedRectangle (bounds, 1.8f);

            // Subtle live Velocity/Mod envelope curve tick across every in-loop slot (scales cleanly down to 11 px rows)
            if (inLoop && bounds.getHeight() >= 11.0f) {
                const float envH = std::max (1.5f, (bounds.getHeight() - 3.0f) * envNorm);
                const float envY = bounds.getBottom() - 1.5f - envH;
                const float tickH = bounds.getHeight() >= 18.0f ? 1.4f : 1.0f;
                g.setColour (pal.scopeTrace.withAlpha (active && fires ? 0.16f : 0.30f));
                g.fillRect (bounds.getX() + 1.5f, envY, std::max (1.0f, bounds.getWidth() - 3.0f), tickH);
            }

            if (active && inLoop && fires) {
                // Active firing step: vertical velocity-height bar rising cleanly from the bottom of the slot!
                const float innerH = std::max (3.0f, bounds.getHeight() - 2.0f);
                const float barH = (bounds.getHeight() >= 10.0f)
                    ? std::max (std::min (innerH, std::max (2.5f, innerH * 0.22f)), innerH * velNorm)
                    : innerH;
                const juce::Rectangle<float> bar (bounds.getX() + 1.0f, bounds.getBottom() - 1.0f - barH,
                                                  std::max (2.0f, bounds.getWidth() - 2.0f), barH);
                const auto fill = outputAudible
                    ? pal.orangeTint.interpolatedWith (pal.orange, 0.55f + 0.45f * velNorm)
                    : pal.controlBorder;
                g.setColour (fill);
                g.fillRoundedRectangle (bar, 1.2f);
                g.setColour (outputAudible ? pal.accentInk : pal.mutedInk);
                g.fillRect (bar.getX(), bar.getY(), bar.getWidth(), std::min (1.8f, bar.getHeight()));
            } else if (active && inLoop && thinned) {
                // Programmed step currently thinned out by negative Macro DENSITY: hollow muted bar outline
                const float innerH = std::max (3.0f, bounds.getHeight() - 2.0f);
                const float barH = std::max (std::min (innerH, 3.0f), innerH * envNorm);
                const juce::Rectangle<float> bar (bounds.getX() + 1.2f, bounds.getBottom() - 1.2f - barH,
                                                  std::max (2.0f, bounds.getWidth() - 2.4f), barH);
                g.setColour (pal.orangeTint.withAlpha (0.35f));
                g.fillRoundedRectangle (bar, 1.0f);
                g.setColour (pal.accentInk.withAlpha (0.65f));
                g.drawRoundedRectangle (bar, 1.0f, 1.0f);
            } else if (isGhost && inLoop) {
                // Live Macro DENSITY ghost hit preview (hollow dot)
                const float dotSz = std::min (4.0f, std::max (2.2f, std::min (bounds.getWidth(), bounds.getHeight()) * 0.35f));
                g.setColour (outputAudible ? pal.accentInk.withAlpha (0.80f) : pal.mutedInk);
                g.drawEllipse (bounds.getCentreX() - dotSz * 0.5f, bounds.getCentreY() - dotSz * 0.5f, dotSz, dotSz, 1.1f);
            } else if (active && ! inLoop) {
                // Saved tail step beyond LEN / LOOP (preserved, non-destructive!)
                g.setColour (pal.accentInk.withAlpha (0.85f));
                g.fillRoundedRectangle (bounds.getX() + 1.5f, bounds.getBottom() - 3.5f,
                                        std::max (2.0f, bounds.getWidth() - 3.0f), 2.2f, 1.0f);
            }

            // Macro ROLL active window cyan top indicator
            if (macroShortened && inLoop) {
                g.setColour (pal.cyan);
                g.fillRect (bounds.getX() + 1.0f, bounds.getY(), std::max (2.0f, bounds.getWidth() - 2.0f), 1.8f);
            }

            // Macro DENSITY ratchet indicator ticks (scaled for compact rows too!)
            if (ratchet > 1 && inLoop && bounds.getHeight() >= 11.0f) {
                const float pitchY = bounds.getHeight() >= 22.0f ? 2.5f : 1.8f;
                const float startTickY = bounds.getY() + (macroShortened ? 2.5f : 1.5f);
                g.setColour (pal.onAccent.withAlpha (0.80f));
                for (int k = 0; k < std::min<int> (ratchet, 3); ++k)
                    g.fillRect (bounds.getX() + 2.0f, startTickY + k * pitchY,
                                std::max (2.0f, bounds.getWidth() - 4.0f), 1.0f);
            }

            // Slot hairline border
            g.setColour (active && inLoop && fires
                ? (outputAudible ? pal.orange : pal.mutedInk)
                : (inLoop ? pal.hairline : pal.hairline.withAlpha (0.55f)));
            g.drawRoundedRectangle (bounds.reduced (0.4f), 1.8f, 0.9f);

            // Live playhead frame
            if (outputAudible && i == playheadStep) {
                g.setColour (pal.isDark ? juce::Colours::white : pal.ink);
                g.drawRoundedRectangle (bounds.reduced (0.5f), 1.8f, 1.8f);
            }
        }
    }

private:
    int gridSize = 16;
    int subdivision = 16;
    int baseLen = 16;
    int activeLen = 16;
    int loopOverride = 0;
    bool macroShortened = false;
    int playheadStep = -1;
    int focusedStep = 0;
    bool outputAudible = true;
    bool dragging = false;
    bool dragPaintValue = false;
    int lastDraggedStep = -1;
    std::array<bool, 64> steps {};
    std::array<bool, 64> stepInActiveLoop {};
    std::array<bool, 64> stepFires {};
    std::array<bool, 64> stepThinned {};
    std::array<bool, 64> ghostHits {};
    std::array<uint8_t, 64> ratchetCounts {};
    std::array<float, 64> envelopeVelNorm {};
    std::array<float, 64> stepVelNorm {};
    float uiScale = 1.0f;
    juce::String parkedBadge;
    slidertheme::ThemePalette pal = slidertheme::ThemePalette::dark();
};

} // namespace sliderui
