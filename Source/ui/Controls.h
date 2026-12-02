#pragma once

#include "../ThemePalette.h"
#include "../DotMatrixFont.h"
#include "../PluginProcessor.h"
#include <juce_gui_basics/juce_gui_basics.h>
#include <algorithm>
#include <array>
#include <cmath>
#include <functional>
#include <memory>

namespace sliderui {

inline constexpr std::array<double, 5> kRates { 1.0 / 3.0, 0.5, 1.0, 2.0, 3.0 };
inline constexpr std::array<const char*, 5> kRateLabels { "1/3", "1/2", "1x", "2x", "3x" };
inline constexpr std::array<double, 8> kGateTicks { 12.0, 18.0, 24.0, 48.0, 72.0, 144.0, 216.0, 288.0 };
inline constexpr std::array<const char*, 8> kGateShortLabels { "1/96", "1/64", "1/48", "1/24", "1/16", "1/8", "3/16", "1/4" };
inline constexpr std::array<const char*, 8> kGateMenuLabels {
    "12 ticks (1/96)", "18 ticks (1/64)", "24 ticks (default / 1/48)",
    "48 ticks (1/24)", "72 ticks (1/16)", "144 ticks (1/8 / Open HH)",
    "216 ticks (3/16)", "288 ticks (1/4)"
};
inline constexpr std::array<const char*, SliderRhythmMidiProcessor::controlCount> kControlNames {
    "Pattern fader", "DIV", "Velocity", "Swing %", "MOD amount", "Mute", "MOD shape",
    "MIDI note", "MIDI channel", "Pattern length", "Step grid", "Solo", "Global Swing", "Macro"
};

inline dotmatrix::DisplayStyle displayStyleFor (const slidertheme::ThemePalette& p) noexcept {
    return { p.lcdBg, p.lcdWell, p.lcdBezel, p.lcdInnerShadow, p.lcdSquareDots, p.lcdGlowHalo };
}

inline int nearestGateIndex (double gateTicks) noexcept {
    int best = 2;
    double bestDiff = 1e9;
    for (int i = 0; i < static_cast<int> (kGateTicks.size()); ++i) {
        const double d = std::abs (gateTicks - kGateTicks[static_cast<size_t> (i)]);
        if (d < bestDiff) { bestDiff = d; best = i; }
    }
    return best;
}

inline juce::String formatChokeLabel (uint16_t chokeMask, int trackCount) {
    int count = 0;
    int firstIdx = -1;
    const int limit = std::clamp (trackCount, 0, sliderseq::maxTracks);
    for (int i = 0; i < limit; ++i) {
        if ((chokeMask & static_cast<uint16_t> (1u << static_cast<unsigned> (i))) != 0u) {
            if (firstIdx < 0) firstIdx = i;
            ++count;
        }
    }
    if (count == 0) return "OFF";
    if (count == 1) return "T" + juce::String (firstIdx + 1).paddedLeft ('0', 2);
    return juce::String (count) + "T";
}

inline juce::String formatSwingText (int swingVal) {
    if (swingVal > 0) return "+" + juce::String (swingVal) + "%";
    return juce::String (swingVal) + "%";
}

inline juce::String formatStepDurationLabel (int subdivision) {
    switch (subdivision) {
        case 12: return "1/8T STEP";
        case 16: return "1/16 STEP";
        case 24: return "1/16T STEP";
        case 32: return "1/32 STEP";
        case 48: return "1/32T STEP";
        case 64: return "1/64 STEP";
        default: return "1/" + juce::String (std::clamp (subdivision, 1, 64)) + " STEP";
    }
}

inline bool isTripletSubdivision (int subdivision) noexcept {
    return subdivision > 0 && (subdivision % 3 == 0);
}

inline void disableKeyboardFocusTree (juce::Component& root) {
    if (dynamic_cast<juce::TextEditor*> (&root) != nullptr)
        return;
    root.setWantsKeyboardFocus (false);
    root.setMouseClickGrabsKeyboardFocus (false);
    for (int i = 0; i < root.getNumChildComponents(); ++i)
        if (auto* child = root.getChildComponent (i))
            disableKeyboardFocusTree (*child);
}

inline juce::String formatMacroSlotTargetValue (int value, int activeZones,
                                                 sliderseq::EndZoneMode bottomMode,
                                                 sliderseq::EndZoneMode topMode) {
    if (sliderseq::isTrackInBottomZone (value, bottomMode)) return "0 BOT";
    if (sliderseq::isTrackInTopZone (value, activeZones, topMode)) return "TOP";
    return "S" + juce::String (std::clamp (value, 1, std::clamp (activeZones, 1, sliderseq::slotsPerTrack))).paddedLeft ('0', 2);
}

inline juce::String formatMacroTargetValue (sliderseq::MacroTarget target, int value) {
    const int v = sliderseq::clampMacroTargetValue (target, value);
    switch (target) {
        case sliderseq::MacroTarget::none:      return "--";
        case sliderseq::MacroTarget::velocity:  return juce::String (v);
        case sliderseq::MacroTarget::modAmount: return juce::String (v);
        case sliderseq::MacroTarget::swing:     return juce::String (v) + "%";
        case sliderseq::MacroTarget::gate:      return juce::String (kGateShortLabels[static_cast<size_t> (std::clamp (v, 0, 7))]);
        case sliderseq::MacroTarget::loopSteps: return v <= 0 ? "OFF" : (juce::String (v) + " ST");
        case sliderseq::MacroTarget::rate:      return juce::String (kRateLabels[static_cast<size_t> (std::clamp (v, 0, 4))]);
        case sliderseq::MacroTarget::velScale:  return juce::String (v) + "%";
        case sliderseq::MacroTarget::slot:
            if (v <= 0) return "0 BOT";
            if (v > sliderseq::slotsPerTrack) return "TOP";
            return "S" + juce::String (v).paddedLeft ('0', 2);
        case sliderseq::MacroTarget::densityUp: return "+" + juce::String (v) + "%";
        case sliderseq::MacroTarget::densityDn: return "-" + juce::String (v) + "%";
        case sliderseq::MacroTarget::humanize:  return "+" + juce::String (v) + "%";
        case sliderseq::MacroTarget::tighten:   return "-" + juce::String (v) + "%";
        case sliderseq::MacroTarget::count:     break;
    }
    return "--";
}

inline juce::String formatMacroBaseValue (sliderseq::MacroTarget target, const sliderseq::Track& track, float slotVelScale) {
    switch (target) {
        case sliderseq::MacroTarget::none:      return "--";
        case sliderseq::MacroTarget::velocity:  return juce::String (track.velocity);
        case sliderseq::MacroTarget::modAmount: return juce::String (track.modAmount);
        case sliderseq::MacroTarget::swing:     return juce::String (track.groove) + "%";
        case sliderseq::MacroTarget::gate:      return juce::String (kGateShortLabels[static_cast<size_t> (nearestGateIndex (track.gateTicks))]);
        case sliderseq::MacroTarget::loopSteps: return track.loopStepsOverride <= 0 ? "OFF" : juce::String (track.loopStepsOverride);
        case sliderseq::MacroTarget::rate:      return juce::String (kRateLabels[static_cast<size_t> (sliderseq::rateToIndex (track.rate))]);
        case sliderseq::MacroTarget::velScale:  return juce::String (std::clamp (static_cast<int> (std::lround (slotVelScale * 100.0f)), 10, 200)) + "%";
        case sliderseq::MacroTarget::slot:
            if (sliderseq::isTrackInBottomZone (track.slot, track.bottomMode)) return "0";
            if (sliderseq::isTrackInTopZone (track.slot, track.activeZones, track.topMode)) return "T";
            return "S" + juce::String (track.slot).paddedLeft ('0', 2);
        case sliderseq::MacroTarget::densityUp:
        case sliderseq::MacroTarget::densityDn:
        case sliderseq::MacroTarget::humanize:
        case sliderseq::MacroTarget::tighten:   return "0%";
        case sliderseq::MacroTarget::count:     break;
    }
    return "--";
}

inline juce::String formatMacroStatus (const sliderseq::Track& track, const sliderseq::Pattern& pattern, int& colourKind) {
    const int mv = std::clamp (track.macroValue, 0, 100);
    const int zCount = std::clamp (track.macroZoneCount, 1, sliderseq::maxMacroZones);
    int boundCount = 0;
    int activeNow = 0;
    juce::StringArray boundNames;
    juce::StringArray activeTags;

    const auto eff = sliderseq::computeEffectiveTrackForPattern (track, pattern);
    for (int i = 0; i < zCount; ++i) {
        const auto& z = track.macroZones[static_cast<size_t> (i)];
        if (z.target == sliderseq::MacroTarget::none) continue;
        ++boundCount;
        const juce::String nm (sliderseq::macroTargetShortLabel (z.target));
        if (! boundNames.contains (nm))
            boundNames.add (nm);
        if (mv > 0 && sliderseq::evaluateMacroZoneProgress (z, mv) > 0.0) {
            ++activeNow;
            if (activeTags.size() < 2) {
                juce::String tag = nm;
                switch (z.target) {
                    case sliderseq::MacroTarget::velocity:  tag = "VEL " + juce::String (eff.velocity); break;
                    case sliderseq::MacroTarget::modAmount: tag = "DEP " + juce::String (eff.modAmount); break;
                    case sliderseq::MacroTarget::swing:     tag = "SWG " + juce::String (eff.groove) + "%"; break;
                    case sliderseq::MacroTarget::gate:      tag = "GT " + juce::String (kGateShortLabels[static_cast<size_t> (nearestGateIndex (eff.gateTicks))]); break;
                    case sliderseq::MacroTarget::loopSteps: tag = eff.loopStepsOverride > 0 ? ("LP " + juce::String (eff.loopStepsOverride)) : "LP OFF"; break;
                    case sliderseq::MacroTarget::rate:      tag = juce::String (kRateLabels[static_cast<size_t> (sliderseq::rateToIndex (eff.rate))]); break;
                    case sliderseq::MacroTarget::velScale:  tag = "VEL " + juce::String (static_cast<int> (std::lround (eff.velocityScale * 100.0f))) + "%"; break;
                    case sliderseq::MacroTarget::slot:      tag = formatMacroTargetValue (sliderseq::MacroTarget::slot, eff.slot); break;
                    case sliderseq::MacroTarget::densityUp: tag = "DENS+"; break;
                    case sliderseq::MacroTarget::densityDn: tag = "DENS-"; break;
                    case sliderseq::MacroTarget::humanize:  tag = "HUM+"; break;
                    case sliderseq::MacroTarget::tighten:   tag = "TIGHT"; break;
                    default: break;
                }
                if (! activeTags.contains (tag))
                    activeTags.add (tag);
            }
        }
    }

    colourKind = 0;
    if (boundCount == 0)
        return juce::String (mv) + juce::String::fromUTF8 ("% \xc2\xb7 NO TARGET");
    if (mv <= 0) {
        juce::String summary = boundNames.size() <= 2
            ? boundNames.joinIntoString ("+")
            : (boundNames[0] + "+" + juce::String (boundNames.size() - 1));
        return "0% " + summary;
    }
    if (activeNow == 0) {
        colourKind = 2;
        return juce::String (mv) + "% DEADZONE";
    }
    colourKind = 1;
    return juce::String (mv) + "% " + activeTags.joinIntoString (" ");
}

inline void forwardWheelToViewport (juce::Component* self, const juce::MouseEvent& event, const juce::MouseWheelDetails& wheel) {
    for (auto* p = self != nullptr ? self->getParentComponent() : nullptr; p != nullptr; p = p->getParentComponent()) {
        if (auto* vp = dynamic_cast<juce::Viewport*> (p)) {
            vp->mouseWheelMove (event.getEventRelativeTo (vp), wheel);
            return;
        }
        for (int i = 0; i < p->getNumChildComponents(); ++i) {
            if (auto* vp = dynamic_cast<juce::Viewport*> (p->getChildComponent (i))) {
                vp->mouseWheelMove (event.getEventRelativeTo (vp), wheel);
                return;
            }
        }
    }
}

// Guarantees endChangeGesture() is fired exactly once if the editor closes while the user is mid-drag on an APVTS slider.
class GestureSafeSliderAttachment final : private juce::Slider::Listener {
public:
    GestureSafeSliderAttachment (juce::AudioProcessorValueTreeState& state,
                                 const juce::String& parameterId,
                                 juce::Slider& sliderIn)
        : slider (sliderIn),
          param (state.getParameter (parameterId)),
          attachment (std::make_unique<juce::AudioProcessorValueTreeState::SliderAttachment> (state, parameterId, sliderIn)) {
        slider.addListener (this);
    }

    ~GestureSafeSliderAttachment() override {
        slider.removeListener (this);
        attachment.reset();
        if (dragging && param != nullptr) {
            dragging = false;
            param->endChangeGesture();
        }
    }

    GestureSafeSliderAttachment (const GestureSafeSliderAttachment&) = delete;
    GestureSafeSliderAttachment& operator= (const GestureSafeSliderAttachment&) = delete;

private:
    void sliderValueChanged (juce::Slider*) override {}
    void sliderDragStarted (juce::Slider*) override { dragging = true; }
    void sliderDragEnded (juce::Slider*) override { dragging = false; }

    juce::Slider& slider;
    juce::RangedAudioParameter* param = nullptr;
    std::unique_ptr<juce::AudioProcessorValueTreeState::SliderAttachment> attachment;
    bool dragging = false;
};

class ZoneFaderLookAndFeel final : public slidertheme::ThemeLookAndFeel {
public:
    explicit ZoneFaderLookAndFeel (const slidertheme::ThemeLookAndFeel* fontProviderIn = nullptr)
        : fontProvider (fontProviderIn) {}

    void setFontProvider (const slidertheme::ThemeLookAndFeel* provider) noexcept { fontProvider = provider; }

    juce::Slider::SliderLayout getSliderLayout (juce::Slider& slider) override {
        auto layout = juce::LookAndFeel_V4::getSliderLayout (slider);
        const int pad = std::min (14, std::max (8, slider.getHeight() / 8));
        layout.sliderBounds = slider.getLocalBounds().reduced (0, pad);
        return layout;
    }

    void drawLinearSlider (juce::Graphics& g, int x, int y, int width, int height,
                           float sliderPos, float, float, const juce::Slider::SliderStyle,
                           juce::Slider& slider) override {
        const auto& p = currentPalette();
        const int activeZones = std::clamp (static_cast<int> (slider.getProperties().getWithDefault ("activeZones", 12)),
                                            1, sliderseq::slotsPerTrack);
        const auto topMode = sliderseq::clampEndZoneMode (static_cast<int> (slider.getProperties().getWithDefault ("topMode", 2)));
        const auto bottomMode = sliderseq::clampEndZoneMode (static_cast<int> (slider.getProperties().getWithDefault ("bottomMode", 1)));
        const bool dimmed = static_cast<bool> (slider.getProperties().getWithDefault ("dimmedTrack", false));

        const int minS = sliderseq::trackMinSlot (bottomMode);
        const int maxS = sliderseq::trackMaxSlot (activeZones, topMode);
        const int curVal = std::clamp (static_cast<int> (std::lround (slider.getValue())), minS, maxS);
        const bool inBot = sliderseq::isTrackInBottomZone (curVal, bottomMode);
        const bool inTop = sliderseq::isTrackInTopZone (curVal, activeZones, topMode);
        const bool inGen = ! inBot && ! inTop;

        const float left = static_cast<float> (x);
        const float top = static_cast<float> (y);
        const float travelTop = top;
        const float travelBottom = top + static_cast<float> (height);
        const float railX = left + std::min (static_cast<float> (width) * 0.625f, static_cast<float> (width) - 22.0f);
        const float span = static_cast<float> (std::max (1, maxS - minS));

        auto yForVal = [&] (int v) noexcept {
            const float prop = static_cast<float> (v - minS) / span;
            return travelBottom - (travelBottom - travelTop) * prop;
        };

        g.setColour (p.faderSlotBg);
        g.fillRoundedRectangle (railX - 3.0f, travelTop - 3.0f, 6.0f, (travelBottom - travelTop) + 6.0f, 1.5f);
        g.setColour (p.controlBorder);
        g.drawRoundedRectangle (railX - 3.0f, travelTop - 3.0f, 6.0f, (travelBottom - travelTop) + 6.0f, 1.5f, 1.0f);

        if (bottomMode != sliderseq::EndZoneMode::off) {
            const float sepBot = (yForVal (0) + yForVal (1)) * 0.5f;
            g.setColour (p.hairline);
            g.drawHorizontalLine (static_cast<int> (std::round (sepBot)), left + 2.0f, left + static_cast<float> (width) - 2.0f);
        }
        if (topMode != sliderseq::EndZoneMode::off) {
            const float sepTop = (yForVal (activeZones) + yForVal (activeZones + 1)) * 0.5f;
            g.setColour (p.hairline);
            g.drawHorizontalLine (static_cast<int> (std::round (sepTop)), left + 2.0f, left + static_cast<float> (width) - 2.0f);
        }

        const int totalSteps = maxS - minS;
        const float stepPx = (travelBottom - travelTop) / static_cast<float> (std::max (1, totalSteps));
        const bool sparseLabels = (totalSteps >= 10) && (stepPx < 13.5f);
        const int numAreaW = std::max (14, static_cast<int> (railX - left) - 22);
        const auto microFont = slidertheme::resolveFontMicro (fontProvider != nullptr ? fontProvider : this, getUiScale());

        for (int z = minS; z <= maxS; ++z) {
            const float markY = yForVal (z);
            const bool isCurrent = (z == curVal);
            const bool isBotTick = sliderseq::isTrackInBottomZone (z, bottomMode);
            const bool isTopTick = sliderseq::isTrackInTopZone (z, activeZones, topMode);

            if (isBotTick) {
                const auto col = dimmed ? p.mutedInk : (bottomMode == sliderseq::EndZoneMode::thru ? p.cyan : p.accentInk);
                g.setColour (col);
                g.setFont (microFont);
                g.drawText ("0", x, static_cast<int> (markY - 6), numAreaW, 12, juce::Justification::centredRight);
                g.drawHorizontalLine (static_cast<int> (std::round (markY)), railX - 15.0f, railX - 6.0f);
                g.drawHorizontalLine (static_cast<int> (std::round (markY)), railX + 6.0f, railX + 15.0f);
            } else if (isTopTick) {
                const auto col = dimmed ? p.mutedInk : (topMode == sliderseq::EndZoneMode::thru ? p.cyan : p.accentInk);
                g.setColour (col);
                g.setFont (microFont);
                g.drawText ("T", x, static_cast<int> (markY - 6), numAreaW, 12, juce::Justification::centredRight);
                g.drawHorizontalLine (static_cast<int> (std::round (markY)), railX - 15.0f, railX - 6.0f);
                g.drawHorizontalLine (static_cast<int> (std::round (markY)), railX + 6.0f, railX + 15.0f);
            } else {
                const bool isFill = (activeZones >= 10 && z >= activeZones - 2)
                                 || (activeZones >= 4 && activeZones < 10 && z == activeZones);
                g.setColour (dimmed ? p.mutedInk : (isCurrent ? p.ink : (isFill ? p.accentInk : p.mutedInk)));
                g.setFont (microFont);
                const bool nearOddCurrent = sparseLabels && inGen && (curVal % 2 != 0)
                                         && ! isCurrent && std::abs (z - curVal) == 1;
                const bool drawNum = ! sparseLabels
                    || isCurrent
                    || (! nearOddCurrent && (z == 1 || z == activeZones || (z % 2 == 0)));
                if (drawNum) {
                    g.drawText (juce::String (z), x, static_cast<int> (markY - 6),
                                numAreaW, 12, juce::Justification::centredRight);
                }
                const float tickHalf = isFill ? 15.0f : (isCurrent ? 13.5f : 11.0f);
                g.drawHorizontalLine (static_cast<int> (std::round (markY)), railX - tickHalf, railX - 6.0f);
                g.drawHorizontalLine (static_cast<int> (std::round (markY)), railX + 6.0f, railX + tickHalf);
            }
        }

        const float capY = juce::jlimit (travelTop, travelBottom, sliderPos);
        const float y1 = yForVal (1);
        if (inGen) {
            g.setColour (dimmed ? p.controlBorder : p.orange);
            g.fillRect (railX - 1.5f, std::min (capY, y1), 3.0f, std::abs (y1 - capY) + 1.0f);
        }

        const juce::Rectangle<float> cap (railX - 19.0f, capY - 7.5f, 38.0f, 15.0f);
        const bool isThruCap = (inTop && topMode == sliderseq::EndZoneMode::thru)
                            || (inBot && bottomMode == sliderseq::EndZoneMode::thru);
        const bool isBlockCap = (inTop && topMode == sliderseq::EndZoneMode::block)
                             || (inBot && bottomMode == sliderseq::EndZoneMode::block);

        g.setColour ((isThruCap || isBlockCap) ? p.panelWell : p.capSurface);
        g.fillRoundedRectangle (cap, 2.0f);
        const auto capAccent = dimmed ? p.controlBorder : (isThruCap ? p.cyan : (isBlockCap ? p.orange : p.controlBorder));
        g.setColour (capAccent);
        g.drawRoundedRectangle (cap, 2.0f, (isThruCap || isBlockCap) ? 1.4f : 1.0f);
        const auto slitCol = dimmed ? p.mutedInk : (isThruCap ? p.cyan : p.orange);
        g.setColour (slitCol);
        g.fillRect (cap.getX() + 6.0f, capY - 1.0f, cap.getWidth() - 12.0f, 2.0f);

        if (static_cast<bool> (slider.getProperties().getWithDefault ("midiBound", false))) {
            g.setColour (p.cyan);
            g.fillEllipse (static_cast<float> (x + width - 6), static_cast<float> (y + 2), 3.5f, 3.5f);
        }
    }

private:
    const slidertheme::ThemeLookAndFeel* fontProvider = nullptr;
};

namespace glyphs {

enum class Kind {
    none = 0,
    chevronLeft,
    chevronRight,
    arrowUp,
    arrowDown,
    closeCross,
    trash,
    undoArrow,
    redoArrow,
    gear,
    sun,
    moon,
    speakerOn,
    speakerOff,
    gripDots,
    plus,
    checkMark
};

inline void draw (juce::Graphics& g, juce::Rectangle<float> area, Kind kind, juce::Colour colour) {
    if (kind == Kind::none || area.isEmpty()) return;
    g.setColour (colour);
    const float cx = area.getCentreX();
    const float cy = area.getCentreY();
    const float sz = std::max (6.0f, std::min (area.getWidth(), area.getHeight()));
    const float r = sz * 0.30f;
    const juce::PathStrokeType stroke (1.45f, juce::PathStrokeType::mitered, juce::PathStrokeType::rounded);

    switch (kind) {
        case Kind::chevronLeft: {
            juce::Path p;
            p.startNewSubPath (cx + r * 0.45f, cy - r * 0.95f);
            p.lineTo (cx - r * 0.55f, cy);
            p.lineTo (cx + r * 0.45f, cy + r * 0.95f);
            g.strokePath (p, stroke);
            break;
        }
        case Kind::chevronRight: {
            juce::Path p;
            p.startNewSubPath (cx - r * 0.45f, cy - r * 0.95f);
            p.lineTo (cx + r * 0.55f, cy);
            p.lineTo (cx - r * 0.45f, cy + r * 0.95f);
            g.strokePath (p, stroke);
            break;
        }
        case Kind::arrowUp: {
            juce::Path p;
            p.startNewSubPath (cx, cy + r * 0.95f);
            p.lineTo (cx, cy - r * 0.85f);
            p.startNewSubPath (cx - r * 0.72f, cy - r * 0.15f);
            p.lineTo (cx, cy - r * 0.90f);
            p.lineTo (cx + r * 0.72f, cy - r * 0.15f);
            g.strokePath (p, stroke);
            break;
        }
        case Kind::arrowDown: {
            juce::Path p;
            p.startNewSubPath (cx, cy - r * 0.95f);
            p.lineTo (cx, cy + r * 0.85f);
            p.startNewSubPath (cx - r * 0.72f, cy + r * 0.15f);
            p.lineTo (cx, cy + r * 0.90f);
            p.lineTo (cx + r * 0.72f, cy + r * 0.15f);
            g.strokePath (p, stroke);
            break;
        }
        case Kind::closeCross: {
            const float d = r * 0.85f;
            juce::Path p;
            p.startNewSubPath (cx - d, cy - d);
            p.lineTo (cx + d, cy + d);
            p.startNewSubPath (cx + d, cy - d);
            p.lineTo (cx - d, cy + d);
            g.strokePath (p, stroke);
            break;
        }
        case Kind::trash: {
            const float w = r * 1.45f;
            const float h = r * 1.75f;
            const float top = cy - h * 0.52f;
            const float bot = cy + h * 0.54f;
            juce::Path p;
            // Lid + handle
            p.startNewSubPath (cx - w * 0.62f, top + 1.8f);
            p.lineTo (cx + w * 0.62f, top + 1.8f);
            p.startNewSubPath (cx - w * 0.24f, top + 1.8f);
            p.lineTo (cx - w * 0.24f, top);
            p.lineTo (cx + w * 0.24f, top);
            p.lineTo (cx + w * 0.24f, top + 1.8f);
            // Bin body
            p.startNewSubPath (cx - w * 0.48f, top + 2.2f);
            p.lineTo (cx - w * 0.38f, bot);
            p.lineTo (cx + w * 0.38f, bot);
            p.lineTo (cx + w * 0.48f, top + 2.2f);
            // Inner vertical ribs
            p.startNewSubPath (cx - w * 0.15f, top + 4.0f);
            p.lineTo (cx - w * 0.13f, bot - 1.8f);
            p.startNewSubPath (cx + w * 0.15f, top + 4.0f);
            p.lineTo (cx + w * 0.13f, bot - 1.8f);
            g.strokePath (p, juce::PathStrokeType (1.15f, juce::PathStrokeType::mitered, juce::PathStrokeType::rounded));
            break;
        }
        case Kind::undoArrow: {
            juce::Path p;
            const float ax = cx - r * 0.95f;
            const float ay = cy - r * 0.25f;
            p.startNewSubPath (ax + r * 0.55f, ay - r * 0.55f);
            p.lineTo (ax, ay);
            p.lineTo (ax + r * 0.55f, ay + r * 0.55f);
            p.startNewSubPath (ax + 0.5f, ay);
            p.lineTo (cx + r * 0.35f, ay);
            p.addArc (cx - r * 0.20f, ay, r * 1.15f, r * 1.15f, 0.0f, juce::MathConstants<float>::pi, false);
            p.lineTo (cx - r * 0.25f, ay + r * 1.15f);
            g.strokePath (p, juce::PathStrokeType (1.35f, juce::PathStrokeType::curved, juce::PathStrokeType::rounded));
            break;
        }
        case Kind::redoArrow: {
            juce::Path p;
            const float ax = cx + r * 0.95f;
            const float ay = cy - r * 0.25f;
            p.startNewSubPath (ax - r * 0.55f, ay - r * 0.55f);
            p.lineTo (ax, ay);
            p.lineTo (ax - r * 0.55f, ay + r * 0.55f);
            p.startNewSubPath (ax - 0.5f, ay);
            p.lineTo (cx - r * 0.35f, ay);
            p.addArc (cx - r * 0.95f, ay, r * 1.15f, r * 1.15f, 0.0f, -juce::MathConstants<float>::pi, false);
            p.lineTo (cx + r * 0.25f, ay + r * 1.15f);
            g.strokePath (p, juce::PathStrokeType (1.35f, juce::PathStrokeType::curved, juce::PathStrokeType::rounded));
            break;
        }
        case Kind::gear: {
            const float outerR = r * 1.05f;
            const float innerR = r * 0.68f;
            const float holeR = r * 0.36f;
            juce::Path p;
            constexpr int teeth = 8;
            for (int i = 0; i < teeth; ++i) {
                const float a0 = (static_cast<float> (i) / teeth) * juce::MathConstants<float>::twoPi;
                const float a1 = a0 + 0.16f;
                const float a2 = a0 + 0.34f;
                const float a3 = a0 + 0.50f;
                const auto pt = [&] (float ang, float rad) {
                    return juce::Point<float> (cx + std::cos (ang) * rad, cy + std::sin (ang) * rad);
                };
                if (i == 0) p.startNewSubPath (pt (a0, innerR));
                else p.lineTo (pt (a0, innerR));
                p.lineTo (pt (a1, outerR));
                p.lineTo (pt (a2, outerR));
                p.lineTo (pt (a3, innerR));
            }
            p.closeSubPath();
            g.strokePath (p, juce::PathStrokeType (1.25f, juce::PathStrokeType::mitered, juce::PathStrokeType::rounded));
            g.drawEllipse (cx - holeR, cy - holeR, holeR * 2.0f, holeR * 2.0f, 1.25f);
            break;
        }
        case Kind::sun: {
            const float coreR = r * 0.54f;
            g.fillEllipse (cx - coreR, cy - coreR, coreR * 2.0f, coreR * 2.0f);
            for (int i = 0; i < 8; ++i) {
                const float a = static_cast<float> (i) * (juce::MathConstants<float>::pi * 0.25f);
                g.drawLine (cx + std::cos (a) * (r * 0.80f), cy + std::sin (a) * (r * 0.80f),
                            cx + std::cos (a) * (r * 1.22f), cy + std::sin (a) * (r * 1.22f), 1.45f);
            }
            break;
        }
        case Kind::moon: {
            const float mr = r * 1.12f;
            const float dx = mr * 0.48f;
            const float dy = -mr * 0.38f;
            const float r2 = mr * 0.86f;
            const float d = std::hypot (dx, dy);
            const float phi = std::atan2 (dy, dx);
            const float alpha = std::acos (std::clamp ((mr * mr + d * d - r2 * r2) / (2.0f * mr * d), -1.0f, 1.0f));
            const float aStart = phi + alpha;
            const float aEnd = phi + juce::MathConstants<float>::twoPi - alpha;

            juce::Path p;
            constexpr int kSegs = 24;
            for (int i = 0; i <= kSegs; ++i) {
                const float a = aStart + (aEnd - aStart) * (static_cast<float> (i) / kSegs);
                const float px = cx + std::cos (a) * mr;
                const float py = cy + std::sin (a) * mr;
                if (i == 0) p.startNewSubPath (px, py);
                else p.lineTo (px, py);
            }
            const float ix = cx + dx;
            const float iy = cy + dy;
            const float bStart = std::atan2 ((cy + std::sin (aEnd) * mr) - iy, (cx + std::cos (aEnd) * mr) - ix);
            const float bEnd = std::atan2 ((cy + std::sin (aStart) * mr) - iy, (cx + std::cos (aStart) * mr) - ix);
            float bSpan = bEnd - bStart;
            while (bSpan > juce::MathConstants<float>::pi) bSpan -= juce::MathConstants<float>::twoPi;
            while (bSpan < -juce::MathConstants<float>::pi) bSpan += juce::MathConstants<float>::twoPi;
            for (int i = 1; i < kSegs; ++i) {
                const float a = bStart + bSpan * (static_cast<float> (i) / kSegs);
                p.lineTo (ix + std::cos (a) * r2, iy + std::sin (a) * r2);
            }
            p.closeSubPath();
            g.fillPath (p);
            break;
        }
        case Kind::speakerOn:
        case Kind::speakerOff: {
            juce::Path body;
            body.startNewSubPath (cx - r * 0.95f, cy - r * 0.36f);
            body.lineTo (cx - r * 0.42f, cy - r * 0.36f);
            body.lineTo (cx + r * 0.08f, cy - r * 0.85f);
            body.lineTo (cx + r * 0.08f, cy + r * 0.85f);
            body.lineTo (cx - r * 0.42f, cy + r * 0.36f);
            body.lineTo (cx - r * 0.95f, cy + r * 0.36f);
            body.closeSubPath();
            g.fillPath (body);
            if (kind == Kind::speakerOn) {
                juce::Path waves;
                waves.addCentredArc (cx + r * 0.15f, cy, r * 0.45f, r * 0.45f, 0.0f, 0.75f, 2.39f, true);
                waves.addCentredArc (cx + r * 0.15f, cy, r * 0.85f, r * 0.85f, 0.0f, 0.65f, 2.49f, true);
                g.strokePath (waves, juce::PathStrokeType (1.25f, juce::PathStrokeType::curved, juce::PathStrokeType::rounded));
            } else {
                juce::Path x;
                x.startNewSubPath (cx + r * 0.38f, cy - r * 0.38f);
                x.lineTo (cx + r * 1.02f, cy + r * 0.38f);
                x.startNewSubPath (cx + r * 1.02f, cy - r * 0.38f);
                x.lineTo (cx + r * 0.38f, cy + r * 0.38f);
                g.strokePath (x, juce::PathStrokeType (1.3f, juce::PathStrokeType::mitered, juce::PathStrokeType::rounded));
            }
            break;
        }
        case Kind::gripDots: {
            const float dx = 3.2f;
            const float dy = 3.2f;
            for (int row = -1; row <= 1; ++row)
                for (int col = 0; col < 2; ++col)
                    g.fillEllipse (cx + (col - 0.5f) * dx - 0.95f, cy + static_cast<float> (row) * dy - 0.95f, 1.9f, 1.9f);
            break;
        }
        case Kind::plus: {
            const float d = r * 0.85f;
            g.drawLine (cx - d, cy, cx + d, cy, 1.5f);
            g.drawLine (cx, cy - d, cx, cy + d, 1.5f);
            break;
        }
        case Kind::checkMark: {
            juce::Path p;
            p.startNewSubPath (cx - r * 0.75f, cy + r * 0.05f);
            p.lineTo (cx - r * 0.18f, cy + r * 0.65f);
            p.lineTo (cx + r * 0.80f, cy - r * 0.60f);
            g.strokePath (p, stroke);
            break;
        }
        case Kind::none:
            break;
    }
}

} // namespace glyphs

class ControlSlider final : public juce::Slider {
public:
    enum class WheelMode { continuousKnob, discreteStep };

    ControlSlider() {
        setWantsKeyboardFocus (false);
        setMouseClickGrabsKeyboardFocus (false);
    }

    WheelMode wheelMode = WheelMode::continuousKnob;
    std::function<bool()> interceptLearn;
    std::function<bool()> allowVerticalWheel;
    std::function<bool()> allowHorizontalWheel;
    std::function<void()> onRightClick;
    std::function<void()> onClickWithoutDrag;

    bool keyPressed (const juce::KeyPress&) override { return false; }

    // Preserves active in-place TextEditor session during live theme changes (re-applies on hide).
    void applyThemeColourSafe (int colourId, juce::Colour colour) {
        if (isBeingEdited()) {
            deferredColours.push_back ({ colourId, colour });
            return;
        }
        setColour (colourId, colour);
    }

    bool isBeingEdited() const {
        for (int i = 0; i < getNumChildComponents(); ++i)
            if (auto* lbl = dynamic_cast<juce::Label*> (getChildComponent (i)))
                if (lbl->isBeingEdited()) return true;
        return false;
    }

    void flushDeferredColoursIfIdle() {
        if (deferredColours.empty() || isBeingEdited()) return;
        for (const auto& [id, col] : deferredColours)
            setColour (id, col);
        deferredColours.clear();
    }

    void syncPickerLabelMode() {
        const bool block = (onClickWithoutDrag != nullptr)
            || static_cast<bool> (getProperties().getWithDefault ("clickOpensPicker", false));
        for (int i = 0; i < getNumChildComponents(); ++i)
            if (auto* lbl = dynamic_cast<slidertheme::AlignedSliderLabel*> (getChildComponent (i)))
                lbl->blockSingleClickEdit = block;
    }

    void lookAndFeelChanged() override {
        juce::Slider::lookAndFeelChanged();
        syncPickerLabelMode();
    }

    void mouseDown (const juce::MouseEvent& event) override {
        juce::Component::SafePointer<ControlSlider> safeSelf (this);
        if (event.mods.isPopupMenu() && onRightClick) {
            learningPress = true;
            deferredDragPending = false;
            deferredDragActive = false;
            draggedPastThreshold = false;
            onRightClick();
            return;
        }
        const bool intercepted = interceptLearn && interceptLearn();
        if (safeSelf == nullptr) return;
        learningPress = intercepted;
        deferredDragActive = false;
        draggedPastThreshold = false;
        if (! learningPress) {
            baseSensitivity = getMouseDragSensitivity();
            if (event.mods.isShiftDown())
                setMouseDragSensitivity (baseSensitivity * 4);
            if (onClickWithoutDrag != nullptr && ! isBeingEdited()) {
                // Defer juce::Slider::mouseDown until the user drags >= 3px so single-click opens picker cleanly.
                deferredDragPending = true;
                return;
            }
            deferredDragPending = false;
            const auto rel = (event.eventComponent == this) ? event : event.getEventRelativeTo (this);
            juce::Slider::mouseDown (rel);
        }
    }

    void mouseDrag (const juce::MouseEvent& event) override {
        if (learningPress) return;
        const auto rel = (event.eventComponent == this) ? event : event.getEventRelativeTo (this);
        if (deferredDragPending) {
            if (rel.getDistanceFromDragStart() < 3)
                return;
            deferredDragPending = false;
            deferredDragActive = true;
            draggedPastThreshold = true;
            juce::Slider::mouseDown (rel);
        }
        juce::Slider::mouseDrag (rel);
    }

    void mouseUp (const juce::MouseEvent& event) override {
        juce::Component::SafePointer<ControlSlider> safeSelf (this);
        const bool shouldFireClick = ! learningPress && deferredDragPending && ! draggedPastThreshold && ! isBeingEdited();
        const bool shouldForwardUp = ! learningPress && (! deferredDragPending || deferredDragActive);
        deferredDragPending = false;
        deferredDragActive = false;
        draggedPastThreshold = false;
        if (shouldForwardUp) {
            const auto rel = (event.eventComponent == this) ? event : event.getEventRelativeTo (this);
            juce::Slider::mouseUp (rel);
            if (safeSelf == nullptr) return;
        }
        if (! learningPress && baseSensitivity > 0)
            setMouseDragSensitivity (baseSensitivity);
        learningPress = false;
        if (shouldFireClick && onClickWithoutDrag)
            onClickWithoutDrag();
    }

    void mouseWheelMove (const juce::MouseEvent& event, const juce::MouseWheelDetails& wheel) override {
        if (! isEnabled()) {
            forwardWheelToViewport (this, event, wheel);
            return;
        }
        const bool altOverride = event.mods.isAltDown();
        const bool allowV = altOverride || (allowVerticalWheel ? allowVerticalWheel() : false);
        const bool allowH = altOverride || (allowHorizontalWheel ? allowHorizontalWheel() : false);
        const int64_t nowMs = juce::Time::currentTimeMillis();
        const int64_t gapMs = nowMs - lastWheelTimeMs;
        if (gapMs > 180) {
            lockedHorizontal = std::abs (wheel.deltaX) > std::abs (wheel.deltaY);
            wheelAccum = 0.0;
        }

        const bool axisAllowed = lockedHorizontal ? allowH : allowV;
        if (! axisAllowed) {
            lastWheelTimeMs = nowMs;
            forwardWheelToViewport (this, event, wheel);
            return;
        }

        // Ignore macOS trackpad inertial coasting tail so faders & knobs stop dead when fingers lift.
        if (wheel.isInertial) {
            wheelAccum = 0.0;
            lastWheelTimeMs = nowMs;
            return;
        }

        const float dir = wheel.isReversed ? -1.0f : 1.0f;
        const double raw = static_cast<double> (lockedHorizontal ? -wheel.deltaX : wheel.deltaY) * static_cast<double> (dir);
        if (std::abs (raw) < (wheel.isSmooth ? 0.0015 : 1e-5)) {
            lastWheelTimeMs = nowMs;
            return;
        }

        const double minV = getMinimum();
        const double maxV = getMaximum();
        const double rangeSpan = maxV - minV;
        if (rangeSpan <= 0.0) {
            lastWheelTimeMs = nowMs;
            return;
        }
        const double interval = getInterval() > 0.0 ? getInterval() : 1.0;

        // Flip direction cleanly without carrying stale opposite-sign residual.
        if (raw * wheelAccum < 0.0)
            wheelAccum = 0.0;

        double deltaUnits = 0.0;
        if (wheelMode == WheelMode::discreteStep) {
            if (! wheel.isSmooth) {
                // Physical mouse wheel: 1 notch = exact 1 step.
                deltaUnits = (raw > 0.0 ? 1.0 : -1.0) * interval;
                wheelAccum = 0.0;
            } else {
                // Trackpad smooth scroll: accumulate sub-pixel deltas until crossing a deliberate detent threshold.
                const double threshold = event.mods.isShiftDown() ? 0.26 : 0.115;
                wheelAccum += raw;
                const int wholeSteps = std::clamp (static_cast<int> (std::trunc (wheelAccum / threshold)), -3, 3);
                if (wholeSteps != 0) {
                    wheelAccum -= static_cast<double> (wholeSteps) * threshold;
                    deltaUnits = static_cast<double> (wholeSteps) * interval;
                }
            }
        } else {
            if (! wheel.isSmooth) {
                const double notchStep = event.mods.isShiftDown()
                    ? interval
                    : std::max (interval, std::round (rangeSpan * 0.03 / interval) * interval);
                deltaUnits = (raw > 0.0 ? 1.0 : -1.0) * notchStep;
                wheelAccum = 0.0;
            } else {
                // Trackpad continuous knob: velocity-mapped nonlinear acceleration + fractional residual accumulator.
                const double dtSec = std::clamp (static_cast<double> (std::max<int64_t> (4, gapMs)) / 1000.0, 0.004, 0.12);
                const double speed = std::abs (raw) / dtSec;
                const double accel = event.mods.isShiftDown()
                    ? 0.20
                    : (1.0 + std::min (5.2, std::pow (std::max (0.0, speed - 0.26), 1.25) * 0.85));
                wheelAccum += raw * 0.62 * rangeSpan * accel;
                const double steps = std::trunc (wheelAccum / interval);
                if (std::abs (steps) >= 1.0) {
                    deltaUnits = steps * interval;
                    wheelAccum -= deltaUnits;
                }
            }
        }
        lastWheelTimeMs = nowMs;

        if (std::abs (deltaUnits) > 0.0) {
            const double next = std::clamp (snapValue (getValue() + deltaUnits, notDragging), minV, maxV);
            if (std::abs (next - getValue()) > 1e-9)
                setValue (next, juce::sendNotificationSync);
        }
    }

private:
    bool learningPress = false;
    bool deferredDragPending = false;
    bool deferredDragActive = false;
    bool draggedPastThreshold = false;
    bool lockedHorizontal = false;
    int64_t lastWheelTimeMs = 0;
    double wheelAccum = 0.0;
    int baseSensitivity = 0;
    std::vector<std::pair<int, juce::Colour>> deferredColours;
};

class ControlButton : public juce::TextButton {
public:
    ControlButton() {
        setWantsKeyboardFocus (false);
        setMouseClickGrabsKeyboardFocus (false);
    }
    explicit ControlButton (const juce::String& name) : juce::TextButton (name) {
        setWantsKeyboardFocus (false);
        setMouseClickGrabsKeyboardFocus (false);
    }
    bool keyPressed (const juce::KeyPress&) override { return false; }
    std::function<bool()> interceptLearn;
    std::function<void(const juce::ModifierKeys&)> onActivated;

    void mouseDown (const juce::MouseEvent& event) override {
        juce::Component::SafePointer<ControlButton> safeSelf (this);
        lastMouseMods = event.mods;
        mouseTriggered = true;
        const bool intercepted = interceptLearn && interceptLearn();
        if (safeSelf == nullptr) return;
        learningPress = intercepted;
        if (! learningPress) juce::TextButton::mouseDown (event);
    }

    void mouseUp (const juce::MouseEvent& event) override {
        juce::Component::SafePointer<ControlButton> safeSelf (this);
        lastMouseMods = event.mods;
        if (! learningPress) {
            juce::TextButton::mouseUp (event);
            if (safeSelf == nullptr) return;
        }
        learningPress = false;
        mouseTriggered = false;
    }

    void clicked (const juce::ModifierKeys& modifiers) override {
        juce::Component::SafePointer<ControlButton> safeSelf (this);
        if (! mouseTriggered && interceptLearn && interceptLearn())
            return;
        if (safeSelf == nullptr) return;
        if (onActivated) {
            const auto mods = mouseTriggered
                ? (modifiers.getRawFlags() != 0 ? modifiers : lastMouseMods)
                : modifiers;
            onActivated (mods);
            if (safeSelf == nullptr) return;
        }
        juce::TextButton::clicked (modifiers);
    }

private:
    bool learningPress = false;
    bool mouseTriggered = false;
    juce::ModifierKeys lastMouseMods;
};

class GlyphButton final : public ControlButton {
public:
    explicit GlyphButton (glyphs::Kind kindIn = glyphs::Kind::none, const juce::String& accessibleName = {})
        : ControlButton (accessibleName), glyphKind (kindIn) {
        getProperties().set ("customPainted", true);
        getProperties().set ("style", "command");
    }

    void setGlyphKind (glyphs::Kind kindIn) {
        if (glyphKind == kindIn) return;
        glyphKind = kindIn;
        repaint();
    }

    glyphs::Kind getGlyphKind() const noexcept { return glyphKind; }

    void paintButton (juce::Graphics& g, bool isHighlighted, bool isDown) override {
        getLookAndFeel().drawButtonBackground (
            g, *this, findColour (juce::TextButton::buttonColourId), isHighlighted, isDown);
        const auto* lnf = dynamic_cast<const slidertheme::ThemeLookAndFeel*> (&getLookAndFeel());
        const auto p = lnf != nullptr ? lnf->currentPalette() : slidertheme::ThemePalette::dark();
        auto col = findColour (juce::TextButton::textColourOffId);
        if (isHighlighted || isDown)
            col = (col == p.mutedInk) ? p.ink : col;
        if (! isEnabled())
            col = col.withMultipliedAlpha (0.35f);
        glyphs::draw (g, getLocalBounds().toFloat().reduced (3.0f), glyphKind, col);
    }

private:
    glyphs::Kind glyphKind = glyphs::Kind::none;
};

class ThemeToggleButton final : public juce::TextButton {
public:
    ThemeToggleButton() {
        setWantsKeyboardFocus (false);
        setMouseClickGrabsKeyboardFocus (false);
        getProperties().set ("customPainted", true);
        getProperties().set ("style", "command");
    }
    bool keyPressed (const juce::KeyPress&) override { return false; }

    void paintButton (juce::Graphics& g, bool shouldDrawButtonAsHighlighted, bool shouldDrawButtonAsDown) override {
        getLookAndFeel().drawButtonBackground (
            g, *this, findColour (juce::TextButton::buttonColourId),
            shouldDrawButtonAsHighlighted, shouldDrawButtonAsDown);
        const auto* lnf = dynamic_cast<const slidertheme::ThemeLookAndFeel*> (&getLookAndFeel());
        const auto p = lnf != nullptr ? lnf->currentPalette() : slidertheme::ThemePalette::dark();
        const auto iconCol = (shouldDrawButtonAsHighlighted || shouldDrawButtonAsDown) ? p.orange : p.accentInk;
        // Show Sun when Dark (click switches to Light) and Moon when Light (click switches to Dark),
        // or show current state clearly: lit Moon in Dark mode, lit Sun in Light mode.
        glyphs::draw (g, getLocalBounds().toFloat().reduced (3.0f),
                      p.isDark ? glyphs::Kind::moon : glyphs::Kind::sun, iconCol);
    }
};

class TrackTitleButton final : public juce::TextButton {
public:
    TrackTitleButton() {
        setWantsKeyboardFocus (false);
        setMouseClickGrabsKeyboardFocus (false);
    }
    bool keyPressed (const juce::KeyPress&) override { return false; }

    void setTitleParts (const juce::String& numberText, const juce::String& nameText, bool dimmedState = false) {
        if (trackNum == numberText && trackName == nameText && dimmed == dimmedState) return;
        trackNum = numberText;
        trackName = nameText;
        dimmed = dimmedState;
        setButtonText (trackNum + " " + trackName);
        repaint();
    }

    void paintButton (juce::Graphics& g, bool shouldDrawButtonAsHighlighted, bool shouldDrawButtonAsDown) override {
        getLookAndFeel().drawButtonBackground (
            g, *this, findColour (juce::TextButton::buttonColourId),
            shouldDrawButtonAsHighlighted, shouldDrawButtonAsDown);
        const auto* lnf = dynamic_cast<const slidertheme::ThemeLookAndFeel*> (&getLookAndFeel());
        const auto p = lnf != nullptr ? lnf->currentPalette() : slidertheme::ThemePalette::dark();
        const auto b = getLocalBounds();
        const juce::Rectangle<int> idxBox (1, 1, 30, std::max (18, b.getHeight() - 2));
        indexDisplay.paint (g, idxBox, dotmatrix::kFont6x12, trackNum,
                            dimmed ? p.lcdNeutral : p.lcdAccent, displayStyleFor (p),
                            juce::Justification::centred, true);

        g.setFont (slidertheme::resolveFontTitle (lnf));
        g.setColour (dimmed ? p.mutedInk : p.ink);
        const int nameX = idxBox.getRight() + 5;
        const int nameW = std::max (20, b.getWidth() - nameX - 12);
        g.drawFittedText (trackName, nameX, 1, nameW, b.getHeight() - 1,
                          juce::Justification::centredLeft, 1, 0.78f);
        slidertheme::drawDropdownCaret (g, static_cast<float> (b.getRight() - 6), b.toFloat().getCentreY() + 0.5f,
                                        (shouldDrawButtonAsHighlighted || shouldDrawButtonAsDown) ? p.ink : p.mutedInk);
    }

private:
    juce::String trackNum;
    juce::String trackName;
    bool dimmed = false;
    dotmatrix::CachedPanel indexDisplay;
};

// Compact 16-dot live playhead strip.
class MiniPlayheadBar final : public juce::Component {
public:
    void setPatternState (uint64_t stepsMask, int activeLen, int playheadStep, bool audible, const slidertheme::ThemePalette& palette) {
        if (mask == stepsMask && len == activeLen && playhead == playheadStep
            && isAudible == audible && pal.isDark == palette.isDark)
            return;
        mask = stepsMask;
        len = std::clamp (activeLen, 1, 64);
        playhead = playheadStep;
        isAudible = audible;
        pal = palette;
        repaint();
    }

    void setPlayheadOnly (int playheadStep) {
        if (playhead == playheadStep) return;
        playhead = playheadStep;
        repaint();
    }

    void paint (juce::Graphics& g) override {
        const auto b = getLocalBounds().toFloat();
        if (b.isEmpty() || ! g.clipRegionIntersects (getLocalBounds())) return;
        g.setColour (pal.lcdBg);
        g.fillRoundedRectangle (b, 1.5f);
        g.setColour (pal.lcdBezel);
        g.drawRoundedRectangle (b.reduced (0.5f), 1.5f, 1.0f);

        const int dots = std::min (len, 16);
        const float padX = 5.0f;
        const float usableW = std::max (16.0f, b.getWidth() - padX * 2.0f);
        const float slotW = usableW / static_cast<float> (dots);
        const float cy = b.getCentreY();
        const int mappedPlay = (playhead >= 0 && len > 0) ? ((playhead * dots) / len) : -1;

        for (int i = 0; i < dots; ++i) {
            const int bucketStart = (i * len) / dots;
            const int bucketEnd = std::max (bucketStart + 1, ((i + 1) * len) / dots);
            bool hasHit = false;
            for (int s = bucketStart; s < bucketEnd && s < 64; ++s)
                if (((mask >> static_cast<unsigned> (s)) & 1ull) != 0ull) { hasHit = true; break; }
            const bool isNow = isAudible && (i == mappedPlay);
            const float cx = padX + (static_cast<float> (i) + 0.5f) * slotW;
            const float r = isNow ? 2.8f : (hasHit ? 2.1f : 1.3f);
            if (isNow) {
                g.setColour (pal.isDark ? juce::Colours::white : pal.ink);
            } else if (hasHit) {
                g.setColour (isAudible ? pal.lcdAccent : pal.lcdNeutral);
            } else {
                g.setColour (pal.lcdWell);
            }
            if (pal.lcdSquareDots)
                g.fillRoundedRectangle (cx - r, cy - r, r * 2.0f, r * 2.0f, 0.7f);
            else
                g.fillEllipse (cx - r, cy - r, r * 2.0f, r * 2.0f);
        }
    }

private:
    uint64_t mask = 0;
    int len = 16;
    int playhead = -1;
    bool isAudible = true;
    slidertheme::ThemePalette pal = slidertheme::ThemePalette::dark();
};

class MidiDragHandle final : public juce::Component, public juce::SettableTooltipClient {
public:
    std::function<juce::File()> onCreateFile;
    std::function<void()> onOpenMenu;
    std::function<juce::String()> getLabelText;

    MidiDragHandle() {
        setWantsKeyboardFocus (false);
        setMouseClickGrabsKeyboardFocus (false);
        setMouseCursor (juce::MouseCursor::DraggingHandCursor);
        setTooltip ("Drag into your DAW to export a MIDI pattern clip; click or right-click to choose bars, scope (all vs focused track), and loop phase");
    }

    bool keyPressed (const juce::KeyPress&) override { return false; }

    void setPalette (const slidertheme::ThemePalette& p) { pal = p; repaint(); }

    void paint (juce::Graphics& g) override {
        const auto bounds = getLocalBounds().toFloat().reduced (0.5f);
        g.setColour (dragging ? pal.orange : pal.orangeTint);
        g.fillRoundedRectangle (bounds, 2.0f);
        g.setColour (dragging ? pal.orange : pal.controlBorder);
        g.drawRoundedRectangle (bounds.reduced (0.5f), 2.0f, 1.0f);
        const auto inkCol = dragging ? pal.onAccent : pal.accentInk;
        glyphs::draw (g, { 3.0f, 3.0f, 12.0f, bounds.getHeight() - 6.0f }, glyphs::Kind::gripDots, inkCol);
        g.setColour (inkCol);
        const auto* lnf = dynamic_cast<const slidertheme::ThemeLookAndFeel*> (&getLookAndFeel());
        g.setFont (slidertheme::resolveFontControl (lnf));
        const auto text = getLabelText ? getLabelText() : juce::String ("MIDI 4 BARS");
        g.drawFittedText (text, getLocalBounds().withTrimmedLeft (15).withTrimmedRight (12),
                          juce::Justification::centred, 1, 0.90f);
        slidertheme::drawDropdownCaret (g, static_cast<float> (getWidth() - 7), bounds.getCentreY() + 0.5f, inkCol);
    }

    void mouseDown (const juce::MouseEvent& event) override {
        dragStarted = false;
        if (event.mods.isPopupMenu() && onOpenMenu) {
            onOpenMenu();
            return;
        }
        dragging = true;
        repaint();
    }

    void mouseDrag (const juce::MouseEvent& event) override {
        if (dragStarted || event.mods.isPopupMenu() || event.getDistanceFromDragStart() < 4)
            return;
        dragStarted = true;
        if (! onCreateFile) return;
        const auto file = onCreateFile();
        if (file.existsAsFile() && file.getSize() > 0)
            juce::DragAndDropContainer::performExternalDragDropOfFiles ({ file.getFullPathName() }, false, this);
        dragging = false;
        repaint();
    }

    void mouseUp (const juce::MouseEvent& event) override {
        const bool wasClick = dragging && ! dragStarted && ! event.mods.isPopupMenu();
        dragging = false;
        dragStarted = false;
        repaint();
        if (wasClick && onOpenMenu)
            onOpenMenu();
    }

private:
    bool dragging = false;
    bool dragStarted = false;
    slidertheme::ThemePalette pal = slidertheme::ThemePalette::dark();
};

} // namespace sliderui
