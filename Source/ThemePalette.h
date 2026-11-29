#pragma once

#include <juce_gui_basics/juce_gui_basics.h>
#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <optional>

namespace slidertheme {

// Pluggable dual-mode colour palette abstraction.
// Every UI control and floating popover depends ONLY on ThemePalette + ThemeLookAndFeel,
// so host forks or upstream builds can swap in any visual skin or plain JUCE defaults without touching feature code.
struct ThemePalette {
    bool isDark = true;
    juce::Colour chassis;
    juce::Colour panelWell;
    juce::Colour capSurface;
    juce::Colour hairline;
    juce::Colour controlBorder;
    juce::Colour ink;
    juce::Colour mutedInk;
    juce::Colour orange;
    juce::Colour accentInk;
    juce::Colour onAccent;
    juce::Colour orangeTint;
    juce::Colour cyan;
    juce::Colour cyanTint;
    juce::Colour muteRed;
    juce::Colour soloCyan;
    juce::Colour scopeBg;
    juce::Colour scopeGrid;
    juce::Colour scopeTrace;
    juce::Colour scopeBarOff;
    juce::Colour faderSlotBg;
    // Recessed dot-matrix display bay tokens
    juce::Colour lcdBg;
    juce::Colour lcdWell;
    juce::Colour lcdBezel;
    juce::Colour lcdInnerShadow;
    juce::Colour lcdWordmark;
    juce::Colour lcdAccent;
    juce::Colour lcdCyan;
    juce::Colour lcdNeutral;
    bool lcdSquareDots = false;
    bool lcdGlowHalo = true;

    static ThemePalette light() noexcept {
        return {
            false,
            juce::Colour (0xfff2efe9), // chassis
            juce::Colour (0xffeae6de), // panelWell
            juce::Colour (0xfff7f5f0), // capSurface
            juce::Colour (0xffd3cec3), // hairline
            juce::Colour (0xff817c70), // controlBorder
            juce::Colour (0xff1a1917), // ink
            juce::Colour (0xff66625a), // mutedInk
            juce::Colour (0xffbf4812), // primary accent fill
            juce::Colour (0xff94320c), // accent ink on light surfaces
            juce::Colours::white,      // ink on solid accent keys
            juce::Colour (0xfff5dcd0), // soft accent tint
            juce::Colour (0xff115979), // secondary cyan accent
            juce::Colour (0xffd7ebf5), // soft cyan tint
            juce::Colour (0xffb63c30), // mute red
            juce::Colour (0xff126993), // solo cyan
            juce::Colour (0xffdee1d8), // scopeBg
            juce::Colour (0xffc9cdc3), // scopeGrid
            juce::Colour (0xff525950), // scopeTrace
            juce::Colour (0xffb8bcb2), // scopeBarOff
            juce::Colour (0xffd9d4c9), // faderSlotBg
            juce::Colour (0xffdee1d8), // lcdBg
            juce::Colour (0xffcfd2c8), // lcdWell
            juce::Colour (0xffbec1b7), // lcdBezel
            juce::Colour (0x3882867c), // lcdInnerShadow
            juce::Colour (0xff1e1f1c), // lcdWordmark
            juce::Colour (0xff872d09), // lcdAccent
            juce::Colour (0xff104f72), // lcdCyan
            juce::Colour (0xff444640), // lcdNeutral
            true,                      // lcdSquareDots
            false                      // lcdGlowHalo
        };
    }

    static ThemePalette dark() noexcept {
        return {
            true,
            juce::Colour (0xff161615), // chassis
            juce::Colour (0xff1c1c1a), // panelWell
            juce::Colour (0xff272724), // capSurface
            juce::Colour (0xff302f2c), // hairline
            juce::Colour (0xff77756c), // controlBorder
            juce::Colour (0xffedebe6), // ink
            juce::Colour (0xff9a968d), // mutedInk
            juce::Colour (0xfff26018), // primary accent fill
            juce::Colour (0xffff9259), // accent ink on dark surfaces
            juce::Colour (0xff100f0e), // ink on solid accent keys
            juce::Colour (0xff361e12), // soft accent tint
            juce::Colour (0xff4dc4e6), // secondary cyan accent
            juce::Colour (0xff162e36), // soft cyan tint
            juce::Colour (0xffea7467), // mute red
            juce::Colour (0xff3ba4dc), // solo cyan
            juce::Colour (0xff0f100f), // scopeBg
            juce::Colour (0xff212320), // scopeGrid
            juce::Colour (0xffb6bab6), // scopeTrace
            juce::Colour (0xff383a37), // scopeBarOff
            juce::Colour (0xff0d0d0c), // faderSlotBg
            juce::Colour (0xff0d0e0d), // lcdBg
            juce::Colour (0xff1c1e1c), // lcdWell
            juce::Colour (0xff302f2c), // lcdBezel
            juce::Colours::transparentBlack, // lcdInnerShadow
            juce::Colour (0xffff9259), // lcdWordmark
            juce::Colour (0xffff9259), // lcdAccent
            juce::Colour (0xff64cde9), // lcdCyan
            juce::Colour (0xffb8b4aa), // lcdNeutral
            false,                     // lcdSquareDots
            true                       // lcdGlowHalo
        };
    }

    static ThemePalette forMode (bool darkMode) noexcept {
        return darkMode ? dark() : light();
    }
};

inline constexpr float kFontMicro   = 11.5f;
inline constexpr float kFontControl = 12.5f;
inline constexpr float kFontValue   = 14.0f;
inline constexpr float kFontTitle   = 15.0f;

inline juce::Font defaultUiFont (float size) {
    return juce::Font (juce::FontOptions (size));
}

inline juce::Font defaultFontMicro (float uiScale = 1.0f) {
    const float safeScale = std::clamp (uiScale, 0.5f, 2.0f);
    return defaultUiFont (std::max (kFontMicro, 10.0f / safeScale));
}

inline juce::String midiNoteName (int midiNote) {
    static constexpr std::array<const char*, 12> pitchNames {
        "C", "C#", "D", "D#", "E", "F", "F#", "G", "G#", "A", "A#", "B"
    };
    const int n = std::clamp (midiNote, 0, 127);
    const int octave = (n / 12) - 2; // Standard C3 = 60, C1 = 36 convention.
    return juce::String (pitchNames[static_cast<size_t> (n % 12)]) + juce::String (octave);
}

namespace detail {
inline bool parseBoundedUnsigned (const juce::String& s, int start, int end, int64_t& out) noexcept {
    if (start >= end) return false;
    int64_t value = 0;
    for (int pos = start; pos < end; ++pos) {
        const auto ch = s[pos];
        if (ch < '0' || ch > '9') return false;
        if (value <= 1000000)
            value = value * 10 + static_cast<int64_t> (ch - '0');
    }
    out = value;
    return true;
}

inline std::optional<int> parsePitchNameOnly (const juce::String& up) noexcept {
    if (up.length() < 2) return std::nullopt;
    int baseSemi = -1;
    switch (up[0]) {
        case 'C': baseSemi = 0; break;
        case 'D': baseSemi = 2; break;
        case 'E': baseSemi = 4; break;
        case 'F': baseSemi = 5; break;
        case 'G': baseSemi = 7; break;
        case 'A': baseSemi = 9; break;
        case 'B': baseSemi = 11; break;
        default: break;
    }
    if (baseSemi < 0) return std::nullopt;
    int pos = 1;
    if (up[pos] == '#') {
        baseSemi += 1;
        ++pos;
    } else if (up[pos] == 'B') {
        baseSemi -= 1;
        ++pos;
    }
    int64_t octSign = 1;
    if (pos < up.length() && up[pos] == '-') {
        octSign = -1;
        ++pos;
    }
    int64_t octMag = 0;
    if (! parseBoundedUnsigned (up, pos, up.length(), octMag))
        return std::nullopt;
    const int64_t oct = octSign * octMag;
    if (oct < -2 || oct > 9)
        return std::nullopt;
    const int64_t midiNote = (oct + 2) * 12 + baseSemi;
    if (midiNote < 0 || midiNote > 127)
        return std::nullopt;
    return static_cast<int> (midiNote);
}
} // namespace detail

inline std::optional<int> tryParseMidiNoteText (const juce::String& text) noexcept {
    const auto trimmed = text.trim();
    if (trimmed.isEmpty())
        return std::nullopt;

    {
        const int start = (trimmed[0] == '+') ? 1 : 0;
        int64_t val = 0;
        if (detail::parseBoundedUnsigned (trimmed, start, trimmed.length(), val)) {
            if (val >= 0 && val <= 127)
                return static_cast<int> (val);
            return std::nullopt;
        }
    }

    const auto up = trimmed.toUpperCase();
    int wsPos = -1;
    for (int i = 0; i < up.length(); ++i) {
        if (juce::CharacterFunctions::isWhitespace (up[i])) {
            wsPos = i;
            break;
        }
    }
    if (wsPos < 0)
        return detail::parsePitchNameOnly (up);

    const auto leftNote = detail::parsePitchNameOnly (up.substring (0, wsPos));
    if (! leftNote.has_value())
        return std::nullopt;
    int pos = wsPos;
    while (pos < up.length() && juce::CharacterFunctions::isWhitespace (up[pos]))
        ++pos;
    int64_t trailing = 0;
    if (! detail::parseBoundedUnsigned (up, pos, up.length(), trailing))
        return std::nullopt;
    if (trailing != *leftNote)
        return std::nullopt;
    return *leftNote;
}

// Parses note names ("C1", "F#2"), MIDI numbers ("36"), combined forms ("C1 36"),
// and partial in-place edits where only one half was edited against the current note
// (e.g. changing "D1 38" -> "D1 36" resolves to 36; "D1 38" -> "C1 38" resolves to 36).
inline int parseMidiNoteText (const juce::String& text, int fallback = 36) noexcept {
    const int safeFallback = std::clamp (fallback, 0, 127);
    if (const auto exact = tryParseMidiNoteText (text))
        return *exact;

    const auto up = text.trim().toUpperCase();
    int wsPos = -1;
    for (int i = 0; i < up.length(); ++i) {
        if (juce::CharacterFunctions::isWhitespace (up[i])) {
            wsPos = i;
            break;
        }
    }
    if (wsPos > 0) {
        const auto leftNote = detail::parsePitchNameOnly (up.substring (0, wsPos));
        int pos = wsPos;
        while (pos < up.length() && juce::CharacterFunctions::isWhitespace (up[pos]))
            ++pos;
        int64_t trailing = -1;
        const bool rightValid = detail::parseBoundedUnsigned (up, pos, up.length(), trailing)
                             && trailing >= 0 && trailing <= 127;
        if (leftNote.has_value() && rightValid) {
            if (*leftNote == safeFallback && trailing != safeFallback)
                return static_cast<int> (trailing);
            if (trailing == safeFallback && *leftNote != safeFallback)
                return *leftNote;
        }
    }
    return safeFallback;
}

inline void drawDropdownCaret (juce::Graphics& g, float cx, float cy, juce::Colour colour) {
    juce::Path tri;
    tri.addTriangle (cx - 3.0f, cy - 1.5f, cx + 3.0f, cy - 1.5f, cx, cy + 2.5f);
    g.setColour (colour);
    g.fillPath (tri);
}

// Label subclass ensuring 0px shift when entering in-place text editing, selecting all text on edit start
// so double-clicking a combined label like "D1 38" replaces cleanly, and releasing keyboard focus on finish
// so Spacebar and host transport shortcuts always pass straight through to the DAW.
class AlignedSliderLabel final : public juce::Label {
public:
    bool blockSingleClickEdit = false;

    AlignedSliderLabel() {
        setWantsKeyboardFocus (false);
        setMouseClickGrabsKeyboardFocus (false);
    }

    bool keyPressed (const juce::KeyPress&) override { return false; }

    void mouseUp (const juce::MouseEvent& event) override {
        if (blockSingleClickEdit) {
            juce::Component::mouseUp (event);
            return;
        }
        juce::Label::mouseUp (event);
    }

    void mouseDoubleClick (const juce::MouseEvent& event) override {
        if (blockSingleClickEdit) {
            juce::Component::mouseDoubleClick (event);
            return;
        }
        juce::Label::mouseDoubleClick (event);
    }

    juce::TextEditor* createEditorComponent() override {
        auto* ed = juce::Label::createEditorComponent();
        if (ed != nullptr) {
            ed->setJustification (getJustificationType());
            ed->setIndents (0, 0);
            ed->setBorder (juce::BorderSize<int> (0));
            ed->setFont (getFont());
        }
        return ed;
    }

    void editorShown (juce::TextEditor* ed) override {
        juce::Label::editorShown (ed);
        if (ed != nullptr)
            ed->selectAll();
    }

    void editorAboutToBeHidden (juce::TextEditor* ed) override {
        juce::Label::editorAboutToBeHidden (ed);
        juce::Component::unfocusAllComponents();
    }
};

// Minimal pluggable LookAndFeel interface shared by all feature components and popovers.
// Can be used standalone (neutral JUCE defaults + system fonts) or subclassed by a custom theme.
class ThemeLookAndFeel : public juce::LookAndFeel_V4 {
public:
    ThemeLookAndFeel() { applyPalette (ThemePalette::dark()); }

    void setUiScale (float scale) noexcept { uiScale = std::clamp (scale, 0.5f, 2.0f); }
    float getUiScale() const noexcept { return uiScale; }

    const ThemePalette& currentPalette() const noexcept { return palette; }

    virtual void applyPalette (const ThemePalette& p) {
        palette = p;
        setColour (juce::Label::textColourId, p.ink);
        setColour (juce::Label::backgroundColourId, juce::Colours::transparentBlack);
        setColour (juce::Label::textWhenEditingColourId, p.ink);
        setColour (juce::Label::backgroundWhenEditingColourId, p.capSurface);
        setColour (juce::Label::outlineWhenEditingColourId, p.accentInk);
        setColour (juce::TextButton::buttonColourId, juce::Colours::transparentBlack);
        setColour (juce::TextButton::buttonOnColourId, p.orange);
        setColour (juce::TextButton::textColourOffId, p.ink);
        setColour (juce::TextButton::textColourOnId, p.onAccent);
        setColour (juce::ComboBox::backgroundColourId, juce::Colours::transparentBlack);
        setColour (juce::ComboBox::outlineColourId, juce::Colours::transparentBlack);
        setColour (juce::ComboBox::textColourId, p.ink);
        setColour (juce::ComboBox::arrowColourId, p.mutedInk);
        setColour (juce::PopupMenu::backgroundColourId, p.chassis);
        setColour (juce::PopupMenu::textColourId, p.ink);
        setColour (juce::PopupMenu::highlightedBackgroundColourId, p.orange);
        setColour (juce::PopupMenu::highlightedTextColourId, p.onAccent);
        setColour (juce::PopupMenu::headerTextColourId, p.mutedInk);
        setColour (juce::Slider::textBoxTextColourId, p.ink);
        setColour (juce::Slider::textBoxBackgroundColourId, juce::Colours::transparentBlack);
        setColour (juce::Slider::textBoxOutlineColourId, juce::Colours::transparentBlack);
        setColour (juce::Slider::textBoxHighlightColourId, p.orange);
        setColour (juce::ScrollBar::thumbColourId, p.controlBorder);
        setColour (juce::ScrollBar::trackColourId, p.panelWell);
        setColour (juce::AlertWindow::backgroundColourId, p.chassis);
        setColour (juce::AlertWindow::textColourId, p.ink);
        setColour (juce::AlertWindow::outlineColourId, p.controlBorder);
        setColour (juce::TextEditor::backgroundColourId, p.capSurface);
        setColour (juce::TextEditor::textColourId, p.ink);
        setColour (juce::TextEditor::highlightColourId, p.orange);
        setColour (juce::TextEditor::highlightedTextColourId, p.onAccent);
        setColour (juce::CaretComponent::caretColourId, p.ink);
        setColour (juce::TextEditor::outlineColourId, p.controlBorder);
        setColour (juce::TextEditor::focusedOutlineColourId, p.orange);
        setColour (juce::TooltipWindow::backgroundColourId, p.capSurface);
        setColour (juce::TooltipWindow::textColourId, p.ink);
        setColour (juce::TooltipWindow::outlineColourId, p.controlBorder);
    }

    virtual juce::Font fontMicro (float scaleOverride = -1.0f) const {
        return defaultFontMicro (scaleOverride > 0.0f ? scaleOverride : uiScale);
    }
    virtual juce::Font fontControl() const { return defaultUiFont (kFontControl); }
    virtual juce::Font fontValue() const   { return defaultUiFont (kFontValue); }
    virtual juce::Font fontTitle() const   { return defaultUiFont (kFontTitle); }

    juce::Label* createSliderTextBox (juce::Slider& slider) override {
        auto* l = new AlignedSliderLabel();
        l->blockSingleClickEdit = static_cast<bool> (slider.getProperties().getWithDefault ("clickOpensPicker", false));
        l->setJustificationType (juce::Justification::centred);
        l->setBorderSize (juce::BorderSize<int> (0));
        l->setKeyboardType (juce::TextInputTarget::textKeyboard);
        l->setColour (juce::Label::textColourId, slider.findColour (juce::Slider::textBoxTextColourId));
        l->setColour (juce::Label::backgroundColourId, juce::Colours::transparentBlack);
        l->setColour (juce::Label::outlineColourId, juce::Colours::transparentBlack);
        l->setColour (juce::Label::textWhenEditingColourId, palette.ink);
        l->setColour (juce::Label::backgroundWhenEditingColourId, palette.capSurface);
        l->setColour (juce::Label::outlineWhenEditingColourId, palette.accentInk);
        l->setFont (fontValue());
        return l;
    }

protected:
    ThemePalette palette = ThemePalette::dark();
    float uiScale = 1.0f;
};

inline juce::Font resolveFontMicro (const ThemeLookAndFeel* lnf, float uiScale = 1.0f) {
    return lnf != nullptr ? lnf->fontMicro (uiScale) : defaultFontMicro (uiScale);
}
inline juce::Font resolveFontControl (const ThemeLookAndFeel* lnf) {
    return lnf != nullptr ? lnf->fontControl() : defaultUiFont (kFontControl);
}
inline juce::Font resolveFontValue (const ThemeLookAndFeel* lnf) {
    return lnf != nullptr ? lnf->fontValue() : defaultUiFont (kFontValue);
}
inline juce::Font resolveFontTitle (const ThemeLookAndFeel* lnf) {
    return lnf != nullptr ? lnf->fontTitle() : defaultUiFont (kFontTitle);
}

} // namespace slidertheme
