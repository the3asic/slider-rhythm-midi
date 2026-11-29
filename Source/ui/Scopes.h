#pragma once

#include "../ThemePalette.h"
#include "../SequencerEngine.h"
#include <juce_gui_basics/juce_gui_basics.h>
#include <algorithm>
#include <cmath>

namespace sliderui {

// Clean, immediately readable 1-beat 16th-note pulse bar monitor for bipolar GLOBAL SWING:
// - Single shared horizontal baseline with 5 pulse positions (1 · e · & · a · 2).
// - Positive GLOBAL SWING (+1..+100%): offbeat pulse bar(s) slide RIGHT (cyan, LATE 50%..75%).
// - Negative GLOBAL SWING (-1..-100%): offbeat pulse bar(s) slide LEFT (amber/orange, EARLY 50%..25%).
// - Respects active SwingGrid (16TH shifts e & a; 8TH shifts & and intermediate 16ths smoothly).
class GlobalSwingScope final : public juce::Component {
public:
    GlobalSwingScope() {
        setWantsKeyboardFocus (false);
        setMouseClickGrabsKeyboardFocus (false);
    }

    bool keyPressed (const juce::KeyPress&) override { return false; }

    void setSwing (int globalSwing, sliderseq::SwingGrid swingGrid,
                   const slidertheme::ThemePalette& palette, float scale = 1.0f) {
        if (swing == globalSwing && grid == swingGrid && pal.isDark == palette.isDark && std::abs (uiScale - scale) < 0.01f)
            return;
        swing = globalSwing;
        grid = swingGrid;
        pal = palette;
        uiScale = scale;
        repaint();
    }

    void paint (juce::Graphics& g) override {
        if (! g.clipRegionIntersects (getLocalBounds())) return;
        const auto b = getLocalBounds().toFloat();
        g.setColour (pal.scopeBg);
        g.fillRect (b);
        g.setColour (pal.lcdBezel);
        g.drawRect (b.reduced (0.5f), 1.0f);
        if (pal.lcdInnerShadow.getAlpha() > 0 && getWidth() > 4 && getHeight() > 4) {
            g.setColour (pal.lcdInnerShadow);
            g.drawHorizontalLine (1, 1.0f, b.getRight() - 1.0f);
        }

        const float padX = 8.0f;
        const bool showBadge = b.getWidth() >= 118.0f;
        const float badgeW = showBadge ? 62.0f : 0.0f;
        const float plotRight = showBadge
            ? std::max (padX + 36.0f, b.getRight() - badgeW - 5.0f)
            : (b.getRight() - padX);
        const float usableW = std::max (20.0f, plotRight - padX);
        const float baseY = b.getBottom() - 6.0f;
        const float topY = b.getY() + 6.0f;
        const float barMaxH = std::max (8.0f, baseY - topY);

        g.setColour (pal.scopeGrid);
        g.drawHorizontalLine (static_cast<int> (std::round (baseY)), b.getX() + 5.0f, plotRight + 3.0f);
        if (showBadge)
            g.drawVerticalLine (static_cast<int> (std::round (plotRight + 4.0f)), topY - 1.0f, baseY + 1.0f);

        constexpr double spanTicks = 288.0;
        const auto activeCol = swing < 0 ? pal.lcdAccent : pal.lcdCyan;
        for (int s = 0; s <= 4; ++s) {
            const double nominal = s * (spanTicks / 4.0);
            const float nomX = padX + static_cast<float> (nominal / spanTicks) * usableW;
            const bool isBeat = (s == 0 || s == 4);
            const bool isEighth = (s == 2);
            const float h = isBeat ? barMaxH : (isEighth ? barMaxH * 0.78f : barMaxH * 0.56f);

            const double offset = sliderseq::grooveOffsetValue (swing, 100, nominal, grid);
            const float shiftedX = padX + static_cast<float> ((nominal + offset) / spanTicks) * usableW;
            const bool moved = std::abs (offset) > 0.5;

            if (moved) {
                g.setColour (pal.scopeGrid.brighter (pal.isDark ? 0.25f : -0.10f));
                g.drawLine (nomX, baseY - h, nomX, baseY, 1.0f);
                const float trailY = baseY - h * 0.5f;
                g.setColour (activeCol.withAlpha (0.55f));
                g.drawLine (nomX, trailY, shiftedX, trailY, 1.5f);
                g.setColour (activeCol);
                g.fillRoundedRectangle (shiftedX - 1.6f, baseY - h, 3.2f, h, 1.0f);
            } else {
                const float bw = isBeat ? 2.6f : 2.0f;
                g.setColour (isBeat ? pal.lcdNeutral : pal.scopeTrace.withAlpha (0.78f));
                g.fillRoundedRectangle (nomX - bw * 0.5f, baseY - h, bw, h, 0.8f);
            }
        }

        if (showBadge) {
            const auto* lnf = dynamic_cast<const slidertheme::ThemeLookAndFeel*> (&getLookAndFeel());
            g.setFont (slidertheme::resolveFontMicro (lnf, uiScale));
            const int ratioPct = std::clamp (50 + static_cast<int> (std::lround (swing * 0.25)), 25, 75);
            const juce::String modeTxt = swing == 0 ? "STRAIGHT"
                                       : (swing > 0 ? ("LATE " + juce::String (ratioPct) + "%")
                                                    : ("EARLY " + juce::String (ratioPct) + "%"));
            g.setColour (swing == 0 ? pal.scopeTrace : activeCol);
            g.drawFittedText (modeTxt, static_cast<int> (plotRight + 6.0f), 0, static_cast<int> (badgeW - 3.0f), getHeight(),
                              juce::Justification::centred, 1, 0.82f);
        }
    }

private:
    int swing = 0;
    sliderseq::SwingGrid grid = sliderseq::SwingGrid::sixteenth;
    float uiScale = 1.0f;
    slidertheme::ThemePalette pal = slidertheme::ThemePalette::dark();
};

} // namespace sliderui
