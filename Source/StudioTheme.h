#pragma once

#include "ThemePalette.h"
#include "SliderRhythmFonts.h"
#include <algorithm>
#include <cmath>

namespace slidertheme {

// Concrete dual-mode Studio LookAndFeel (Dark anodized graphite & Light warm silver-white surfaces)
// with bundled Geist Medium (SIL OFL) silkscreen typography.
// Optional skin layer: all UI feature popovers and controls depend only on ThemePalette.h.
inline juce::Typeface::Ptr studioTypeface() {
    static const juce::Typeface::Ptr tf = juce::Typeface::createSystemTypefaceFor (
        SliderRhythmFonts::GeistMedium_ttf, SliderRhythmFonts::GeistMedium_ttfSize);
    return tf;
}

inline juce::Font studioFont (float size) {
    return juce::Font (juce::FontOptions (studioTypeface()).withHeight (size));
}

class StudioLookAndFeel : public ThemeLookAndFeel {
public:
    StudioLookAndFeel() { applyPalette (ThemePalette::dark()); }

    juce::Font fontMicro (float scaleOverride = -1.0f) const override {
        const float s = scaleOverride > 0.0f ? scaleOverride : uiScale;
        const float safeScale = std::clamp (s, 0.5f, 2.0f);
        return studioFont (std::max (kFontMicro, 10.0f / safeScale));
    }
    juce::Font fontControl() const override { return studioFont (kFontControl); }
    juce::Font fontValue() const override   { return studioFont (kFontValue); }
    juce::Font fontTitle() const override   { return studioFont (kFontTitle); }

    juce::Font getTextButtonFont (juce::TextButton& button, int) override {
        if (static_cast<bool> (button.getProperties().getWithDefault ("plainText", false)))
            return fontValue();
        return fontControl();
    }

    juce::Font getComboBoxFont (juce::ComboBox&) override {
        return fontValue();
    }

    juce::Font getLabelFont (juce::Label& label) override {
        const auto* parent = label.getParentComponent();
        if (dynamic_cast<const juce::Slider*> (parent) != nullptr
            || dynamic_cast<const juce::ComboBox*> (parent) != nullptr)
            return fontValue();
        return fontControl();
    }

    juce::Font getPopupMenuFont() override {
        return fontValue();
    }

    void getIdealPopupMenuItemSize (const juce::String& text, bool isSeparator,
                                    int standardMenuItemHeight, int& idealWidth, int& idealHeight) override {
        if (isSeparator) {
            idealWidth = 50;
            idealHeight = 8;
            return;
        }
        const auto font = getPopupMenuFont();
        juce::GlyphArrangement glyphs;
        glyphs.addLineOfText (font, text, 0.0f, 0.0f);
        idealWidth = std::max (140, static_cast<int> (std::ceil (glyphs.getBoundingBox (0, -1, true).getWidth())) + 52);
        idealHeight = std::max (24, standardMenuItemHeight > 0 ? standardMenuItemHeight : 24);
    }

    void drawPopupMenuItem (juce::Graphics& g, const juce::Rectangle<int>& area,
                            bool isSeparator, bool isActive, bool isHighlighted, bool isTicked,
                            bool hasSubMenu, const juce::String& text, const juce::String& shortcutKeyText,
                            const juce::Drawable* icon, const juce::Colour* textColourToUse) override {
        if (isSeparator) {
            g.setColour (palette.hairline);
            g.drawHorizontalLine (area.getCentreY(), static_cast<float> (area.getX() + 6), static_cast<float> (area.getRight() - 6));
            return;
        }

        const auto r = area.reduced (2, 0);
        if (isHighlighted && isActive) {
            g.setColour (palette.orange);
            g.fillRoundedRectangle (r.toFloat(), 2.0f);
        }

        const auto fg = (isHighlighted && isActive) ? palette.onAccent
            : (textColourToUse != nullptr ? *textColourToUse : palette.ink);
        g.setColour (isActive ? fg : fg.withMultipliedAlpha (0.45f));

        // Dedicated 20px left tick gutter so checked items never crowd menu labels.
        const int tickGutter = 20;
        if (isTicked) {
            const float cx = static_cast<float> (r.getX() + 10);
            const float cy = r.toFloat().getCentreY();
            g.fillEllipse (cx - 2.6f, cy - 2.6f, 5.2f, 5.2f);
        } else if (icon != nullptr) {
            icon->drawWithin (g, r.withWidth (tickGutter).reduced (3).toFloat(),
                              juce::RectanglePlacement::centred, 1.0f);
        }

        auto textArea = r.withTrimmedLeft (tickGutter + 2).withTrimmedRight (hasSubMenu ? 18 : 8);
        g.setFont (getPopupMenuFont());
        g.drawFittedText (text, textArea, juce::Justification::centredLeft, 1, 0.85f);

        if (shortcutKeyText.isNotEmpty()) {
            g.setFont (fontMicro (uiScale));
            g.drawText (shortcutKeyText, textArea, juce::Justification::centredRight, false);
        }
        if (hasSubMenu) {
            juce::Path arrow;
            const float ax = static_cast<float> (r.getRight() - 9);
            const float ay = r.toFloat().getCentreY();
            arrow.addTriangle (ax - 2.0f, ay - 3.5f, ax - 2.0f, ay + 3.5f, ax + 2.5f, ay);
            g.fillPath (arrow);
        }
    }

    bool isAccentFill (const juce::Colour& c) const noexcept {
        return c == palette.orange || c == palette.muteRed || c == palette.soloCyan
            || c == palette.orangeTint || c == palette.cyanTint;
    }

    // Four clean control morphologies:
    // 1. "command"  : calm bordered key + optional 4px status LED ("statusLed" ARGB int)
    // 2. "toggle"   : solid accent fill when active (M, S, active LEARN)
    // 3. "segment"  : 5-segment Rate selector / Bank tab (subtle tint + 2px bottom indicator bar)
    // 4. "dropdown" : clean silkscreen label + right-aligned caret
    void drawButtonBackground (juce::Graphics& g, juce::Button& button,
                               const juce::Colour& backgroundColour,
                               bool isHighlighted, bool isDown) override {
        const auto bounds = button.getLocalBounds().toFloat().reduced (0.5f);
        const auto& props = button.getProperties();
        const auto style = props.getWithDefault ("style", "").toString();
        const bool isSegment = (style == "segment");
        const bool isCommand = (style == "command");
        const bool isSegmentActive = static_cast<bool> (props.getWithDefault ("segmentActive", false));
        const bool accent = isAccentFill (backgroundColour);

        if (isSegment) {
            if (isSegmentActive) {
                g.setColour (palette.capSurface);
                g.fillRoundedRectangle (bounds, 1.5f);
                g.setColour (palette.orange);
                g.fillRect (bounds.getX() + 3.0f, bounds.getBottom() - 2.2f,
                            std::max (4.0f, bounds.getWidth() - 6.0f), 2.0f);
            } else if (isHighlighted || isDown) {
                g.setColour (isDown ? palette.panelWell : palette.capSurface.withAlpha (0.65f));
                g.fillRoundedRectangle (bounds, 1.5f);
            }
            if (button.hasKeyboardFocus (false)) {
                g.setColour (palette.controlBorder);
                g.drawRoundedRectangle (bounds.reduced (0.5f), 1.5f, 1.0f);
            }
            return;
        }

        if (accent) {
            auto fill = backgroundColour;
            if (isDown) fill = fill.darker (0.10f);
            else if (isHighlighted) fill = palette.isDark ? fill.brighter (0.08f) : fill.darker (0.05f);
            g.setColour (fill);
            g.fillRoundedRectangle (bounds, 2.0f);
        } else if (isCommand) {
            g.setColour (isDown ? palette.panelWell : (isHighlighted ? palette.capSurface : palette.chassis));
            g.fillRoundedRectangle (bounds, 2.0f);
            g.setColour (isHighlighted || isDown ? palette.controlBorder : palette.hairline);
            g.drawRoundedRectangle (bounds.reduced (0.5f), 2.0f, 1.0f);
        } else if (isHighlighted || isDown) {
            g.setColour (isDown ? palette.panelWell : palette.capSurface);
            g.fillRoundedRectangle (bounds, 2.0f);
        }

        if (button.hasKeyboardFocus (false) || (! accent && ! isCommand && (isDown || isHighlighted))) {
            const bool solid = backgroundColour == palette.orange || backgroundColour == palette.muteRed
                            || backgroundColour == palette.soloCyan;
            g.setColour (solid ? palette.onAccent : palette.controlBorder);
            g.drawRoundedRectangle (bounds.reduced (0.5f), 2.0f, 1.0f);
        }
    }

    void drawButtonText (juce::Graphics& g, juce::TextButton& button,
                         bool isMouseOverButton, bool isButtonDown) override {
        const auto& props = button.getProperties();
        if (static_cast<bool> (props.getWithDefault ("customPainted", false)))
            return;

        const bool dropdown = static_cast<bool> (props.getWithDefault ("dropdown", false));
        const bool alignLeft = static_cast<bool> (props.getWithDefault ("alignLeft", false));
        const bool hasLed = props.contains ("statusLed") && static_cast<int> (props["statusLed"]) != 0;
        const bool hasMidiBadge = static_cast<bool> (props.getWithDefault ("midiBound", false));

        const auto font = getTextButtonFont (button, button.getHeight());
        g.setFont (font);

        auto textColour = button.findColour (button.getToggleState()
            ? juce::TextButton::textColourOnId : juce::TextButton::textColourOffId);
        if (! button.isEnabled())
            textColour = textColour.withMultipliedAlpha (0.42f);
        else if ((isMouseOverButton || isButtonDown) && textColour == palette.mutedInk)
            textColour = palette.ink;

        auto area = button.getLocalBounds().reduced (4, 0);
        if (hasLed) {
            const auto ledCol = juce::Colour (static_cast<juce::uint32> (static_cast<int64_t> (props["statusLed"])));
            const float cy = area.toFloat().getCentreY();
            g.setColour (ledCol);
            g.fillEllipse (static_cast<float> (area.getX() + 2), cy - 2.2f, 4.4f, 4.4f);
            area.removeFromLeft (9);
        }

        g.setColour (textColour);
        const auto raw = button.getButtonText();
        if (dropdown) {
            const auto textArea = alignLeft ? area.withTrimmedLeft (2).withTrimmedRight (12) : area.withTrimmedLeft (3).withTrimmedRight (11);
            g.drawFittedText (raw, textArea, alignLeft ? juce::Justification::centredLeft : juce::Justification::centred, 1, 0.80f);
            drawDropdownCaret (g, static_cast<float> (area.getRight() - 5), area.toFloat().getCentreY() + 0.5f,
                               (isMouseOverButton || isButtonDown) ? palette.ink : palette.mutedInk);
        } else {
            g.drawFittedText (raw, area, alignLeft ? juce::Justification::centredLeft : juce::Justification::centred, 1, 0.80f);
        }

        if (hasMidiBadge) {
            g.setColour (palette.cyan);
            g.fillEllipse (static_cast<float> (button.getWidth() - 6), 3.0f, 3.5f, 3.5f);
        }
    }

    void drawComboBox (juce::Graphics& g, int width, int height, bool isButtonDown,
                       int, int, int, int, juce::ComboBox& box) override {
        if (isButtonDown || box.isMouseOver (true) || box.hasKeyboardFocus (true)) {
            const auto bounds = box.getLocalBounds().toFloat().reduced (0.5f);
            g.setColour (isButtonDown ? palette.panelWell : palette.capSurface);
            g.fillRoundedRectangle (bounds, 1.5f);
            g.setColour (palette.controlBorder);
            g.drawRoundedRectangle (bounds.reduced (0.5f), 1.5f, 1.0f);
        }
        drawDropdownCaret (g, static_cast<float> (width) - 9.0f, static_cast<float> (height) * 0.5f + 0.5f, palette.mutedInk);
    }

    void positionComboBoxText (juce::ComboBox& box, juce::Label& label) override {
        label.setBounds (box.getLocalBounds().reduced (12, 0));
        label.setBorderSize (juce::BorderSize<int> (0));
        label.setFont (getComboBoxFont (box));
        label.setJustificationType (juce::Justification::centred);
    }

    void drawLinearSlider (juce::Graphics& g, int x, int y, int width, int height,
                           float sliderPos, float minSliderPos, float maxSliderPos,
                           const juce::Slider::SliderStyle style, juce::Slider& slider) override {
        if (style == juce::Slider::LinearBarVertical || style == juce::Slider::LinearBar) {
            if (slider.isMouseOverOrDragging()) {
                g.setColour (palette.capSurface.withAlpha (0.75f));
                g.fillRect (x + 1, y + 1, std::max (0, width - 2), std::max (0, height - 2));
            }
            if (static_cast<bool> (slider.getProperties().getWithDefault ("midiBound", false))) {
                g.setColour (palette.cyan);
                g.fillEllipse (static_cast<float> (x + width - 6), static_cast<float> (y + 2), 3.5f, 3.5f);
            }
            return;
        }
        juce::LookAndFeel_V4::drawLinearSlider (g, x, y, width, height, sliderPos, minSliderPos, maxSliderPos, style, slider);
    }

    void drawRotarySlider (juce::Graphics& g, int x, int y, int width, int height,
                           float sliderPos, float startAngle, float endAngle,
                           juce::Slider& slider) override {
        const float size = static_cast<float> (std::min (width, height));
        const float arcRadius = size * 0.5f - 2.0f;
        const float radius = arcRadius - 2.6f;
        if (radius <= 0.0f) return;
        const juce::Point<float> centre (x + width * 0.5f, y + height * 0.5f);
        const float angle = juce::jmap (sliderPos, startAngle, endAngle);

        juce::Path trackArc;
        trackArc.addCentredArc (centre.x, centre.y, arcRadius, arcRadius,
                                0.0f, startAngle, endAngle, true);
        g.setColour (palette.controlBorder);
        g.strokePath (trackArc, juce::PathStrokeType (1.9f, juce::PathStrokeType::curved, juce::PathStrokeType::rounded));

        const bool isMidBipolar = static_cast<bool> (slider.getProperties().getWithDefault ("bipolarMid", false));
        const bool isBipolar = isMidBipolar || (slider.getMinimum() < 0.0 && slider.getMaximum() > 0.0);
        const float originAngle = isMidBipolar
            ? juce::jmap (0.5f, startAngle, endAngle)
            : (isBipolar
                ? juce::jmap (static_cast<float> ((0.0 - slider.getMinimum()) / (slider.getMaximum() - slider.getMinimum())),
                              startAngle, endAngle)
                : startAngle);

        if (std::abs (angle - originAngle) > 0.01f) {
            juce::Path activeArc;
            activeArc.addCentredArc (centre.x, centre.y, arcRadius, arcRadius,
                                     0.0f, std::min (originAngle, angle), std::max (originAngle, angle), true);
            const auto accent = isMidBipolar
                ? (angle < originAngle ? palette.cyan : palette.orange)
                : slider.findColour (juce::Slider::rotarySliderFillColourId);
            g.setColour (accent.isOpaque() ? accent : palette.orange);
            g.strokePath (activeArc, juce::PathStrokeType (2.2f, juce::PathStrokeType::curved, juce::PathStrokeType::rounded));
        }

        const juce::Rectangle<float> cap (centre.x - radius, centre.y - radius, radius * 2.0f, radius * 2.0f);
        g.setColour (palette.capSurface);
        g.fillEllipse (cap);
        g.setColour (palette.controlBorder);
        g.drawEllipse (cap, 1.0f);

        const auto at = [centre] (float a, float d) {
            return centre + juce::Point<float> (std::sin (a), -std::cos (a)) * d;
        };
        g.setColour (palette.ink);
        g.drawLine ({ at (angle, radius * 0.24f), at (angle, radius * 0.85f) }, 1.8f);

        if (static_cast<bool> (slider.getProperties().getWithDefault ("midiBound", false))) {
            g.setColour (palette.cyan);
            g.fillEllipse (static_cast<float> (x + width - 5), static_cast<float> (y + 1), 3.5f, 3.5f);
        }
    }

    void drawScrollbar (juce::Graphics& g, juce::ScrollBar&, int x, int y, int width, int height,
                        bool isScrollbarVertical, int thumbStartPosition, int thumbSize,
                        bool isMouseOver, bool isMouseDown) override {
        g.setColour (palette.panelWell);
        g.fillRect (x, y, width, height);
        const auto thumbColour = (isMouseOver || isMouseDown) ? palette.mutedInk : palette.controlBorder;
        g.setColour (thumbColour);
        if (isScrollbarVertical)
            g.fillRoundedRectangle (static_cast<float> (x + 2), static_cast<float> (thumbStartPosition + 1),
                                    static_cast<float> (std::max (2, width - 4)), static_cast<float> (std::max (8, thumbSize - 2)), 2.0f);
        else
            g.fillRoundedRectangle (static_cast<float> (thumbStartPosition + 1), static_cast<float> (y + 2),
                                    static_cast<float> (std::max (8, thumbSize - 2)), static_cast<float> (std::max (2, height - 4)), 2.0f);
    }

    void drawCornerResizer (juce::Graphics& g, int w, int h, bool over, bool down) override {
        g.setColour (over || down ? palette.ink : palette.controlBorder);
        for (float inset : { 4.5f, 8.0f })
            g.drawLine (w - inset, h - 1.5f, w - 1.5f, h - inset, 1.2f);
    }
};

} // namespace slidertheme
