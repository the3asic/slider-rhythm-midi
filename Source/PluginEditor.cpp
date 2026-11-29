#include "PluginEditor.h"
#include "MappingPresets.h"
#include "MidiExporter.h"
#include "PatternPresets.h"

namespace {
const juce::Colour chassis { 0xffbfbcb2 }, panel { 0xffdedacf }, ink { 0xff272724 };
const juce::Colour key { 0xffcbc7bb }, border { 0xff878278 }, orange { 0xffed883e };
const juce::Colour legendOrange { 0xffa64716 }, muteRed { 0xffdf8b82 }, soloAmber { 0xffefbe62 };
constexpr int trackWidth = 244;
constexpr int trackHeight = 665;
constexpr int windowGutter = 24;
constexpr int windowChromeHeight = 94;
constexpr int minWindowWidth = 980;
constexpr int maxWindowWidth = 2560;

const std::array<double, 5> rates { 1.0 / 3.0, .5, 1.0, 2.0, 3.0 };
const std::array<const char*, 5> rateLabels { "1/3", "1/2", "1x", "2x", "3x" };
class DrumMachineLookAndFeel : public juce::LookAndFeel_V4 {
public:
    DrumMachineLookAndFeel() : juce::LookAndFeel_V4 (getLightColourScheme()) {
        setColour (juce::Label::textColourId, ink);
        setColour (juce::TextButton::buttonColourId, key);
        setColour (juce::TextButton::buttonOnColourId, orange);
        setColour (juce::TextButton::textColourOffId, ink);
        setColour (juce::TextButton::textColourOnId, ink);
        setColour (juce::ComboBox::backgroundColourId, panel);
        setColour (juce::ComboBox::outlineColourId, border);
        setColour (juce::ComboBox::textColourId, ink);
        setColour (juce::PopupMenu::backgroundColourId, panel);
        setColour (juce::PopupMenu::textColourId, ink);
        setColour (juce::PopupMenu::highlightedBackgroundColourId, orange);
        setColour (juce::PopupMenu::highlightedTextColourId, ink);
        setColour (juce::Slider::textBoxTextColourId, ink);
        setColour (juce::Slider::textBoxOutlineColourId, border);
        setColour (juce::ScrollBar::thumbColourId, border);
        setColour (juce::AlertWindow::backgroundColourId, panel);
        setColour (juce::AlertWindow::textColourId, ink);
    }

    void drawRotarySlider (juce::Graphics& g, int x, int y, int width, int height,
                           float position, float startAngle, float endAngle, juce::Slider&) override {
        const juce::Point<float> centre (x + width * .5f, y + height * .5f);
        const float radius = std::min (width, height) * .33f;
        if (radius < 2.0f)
            return;

        const auto at = [centre] (float angle, float distance) {
            return centre + juce::Point<float> (std::sin (angle), -std::cos (angle)) * distance;
        };
        const float pointerAngle = juce::jmap (position, startAngle, endAngle);
        for (int i = 0; i <= 10; ++i) {
            const float angle = juce::jmap (static_cast<float> (i) / 10, startAngle, endAngle);
            g.setColour (angle <= pointerAngle ? legendOrange : border);
            g.drawLine ({ at (angle, radius + 3.0f), at (angle, radius + 5.5f) }, 1.1f);
        }

        const juce::Rectangle<float> cap (centre.x - radius, centre.y - radius, radius * 2, radius * 2);
        g.setColour (ink.withAlpha (.28f));
        g.fillEllipse (cap.translated (0, 2.0f));
        g.setGradientFill (juce::ColourGradient (juce::Colour (0xffe4e1d7), cap.getTopLeft(),
                                                 juce::Colour (0xff918d83), cap.getBottomLeft(), false));
        g.fillEllipse (cap);
        g.setColour (ink.withAlpha (.65f));
        g.drawEllipse (cap, 1.0f);
        g.setColour (ink);
        g.drawLine ({ at (pointerAngle, radius * .27f), at (pointerAngle, radius * .83f) }, 2.2f);
    }
};

class CompactButtonLookAndFeel final : public DrumMachineLookAndFeel {
public:
    juce::Font getTextButtonFont (juce::TextButton&, int) override {
        return juce::Font (juce::FontOptions (11.0f, juce::Font::bold));
    }
};

class PatternFaderLookAndFeel final : public DrumMachineLookAndFeel {
public:
    void drawLinearSlider (juce::Graphics& g, int x, int y, int width, int height,
                           float sliderPos, float, float, const juce::Slider::SliderStyle,
                           juce::Slider& slider) override {
        const auto left = static_cast<float> (x);
        const auto top = static_cast<float> (y);
        const auto centre = left + width * .5f;
        const auto travelTop = top + 9.0f;
        const auto travelBottom = top + height - 9.0f;

        g.setColour (juce::Colour (0xff353431));
        g.fillRoundedRectangle (centre - 5.5f, top, 11.0f, static_cast<float> (height), 4.0f);
        g.setColour (juce::Colour (0xff716c62));
        g.drawRoundedRectangle (centre - 5.5f, top, 11.0f, static_cast<float> (height), 4.0f, 1.0f);

        g.setFont (juce::Font (juce::FontOptions (10.0f, juce::Font::bold)));
        const int first = static_cast<int> (slider.getMinimum());
        const int last = slider.isEnabled() ? static_cast<int> (slider.getMaximum()) : first;
        for (int value = first; value <= last; ++value) {
            const float fraction = static_cast<float> (slider.valueToProportionOfLength (value));
            const float markY = travelBottom - (travelBottom - travelTop) * fraction;
            const bool topZone = value == last && static_cast<bool> (slider.getProperties()["topZone"]);
            g.setColour (value >= 10 || topZone ? legendOrange : border);
            g.drawText (topZone ? "T" : juce::String (value), x + 1, static_cast<int> (markY - 7),
                        18, 14, juce::Justification::centredRight);
            g.drawHorizontalLine (static_cast<int> (std::round (markY)), centre - 20.0f, centre - 10.0f);
            g.drawHorizontalLine (static_cast<int> (std::round (markY)), centre + 10.0f, centre + 20.0f);
        }

        const auto capY = juce::jlimit (top + 8.5f, top + height - 8.5f, sliderPos);
        const juce::Rectangle<float> cap (centre - 28.0f, capY - 8.5f, 56.0f, 17.0f);
        g.setColour (juce::Colours::black.withAlpha (.6f));
        g.fillRoundedRectangle (cap.translated (0, 3), 3.0f);
        g.setGradientFill (juce::ColourGradient (juce::Colour (0xfffbf7ed), cap.getTopLeft(),
                                                 juce::Colour (0xffaea89b), cap.getBottomLeft(), false));
        g.fillRoundedRectangle (cap, 3.0f);
        g.setColour (juce::Colour (0xff716c62));
        g.drawRoundedRectangle (cap, 3.0f, 1.0f);
        g.setColour (juce::Colour (0xff766f63).withAlpha (.85f));
        for (int ridge = 4; ridge <= 12; ridge += 4)
            g.drawHorizontalLine (static_cast<int> (cap.getY()) + ridge, cap.getX() + 5, cap.getRight() - 5);
    }
};

class LearnableSlider final : public juce::Slider {
public:
    std::function<bool()> interceptLearn;
    void mouseDown (const juce::MouseEvent& event) override {
        learningPress = interceptLearn && interceptLearn();
        if (! learningPress) juce::Slider::mouseDown (event);
    }
    void mouseDrag (const juce::MouseEvent& event) override {
        if (! learningPress) juce::Slider::mouseDrag (event);
    }
    void mouseUp (const juce::MouseEvent& event) override {
        if (! learningPress) juce::Slider::mouseUp (event);
        learningPress = false;
    }
private:
    bool learningPress = false;
};

class LearnableButton : public juce::TextButton {
public:
    using juce::TextButton::TextButton;
    std::function<bool()> interceptLearn;
    void mouseDown (const juce::MouseEvent& event) override {
        learningPress = interceptLearn && interceptLearn();
        if (! learningPress) juce::TextButton::mouseDown (event);
    }
    void mouseUp (const juce::MouseEvent& event) override {
        if (! learningPress) juce::TextButton::mouseUp (event);
        learningPress = false;
    }
protected:
    bool isLearningPress() const { return learningPress; }
private:
    bool learningPress = false;
};

class LearnableComboBox final : public juce::ComboBox {
public:
    std::function<bool()> interceptLearn;
    void mouseDown (const juce::MouseEvent& event) override {
        if (interceptLearn && interceptLearn()) return;
        juce::ComboBox::mouseDown (event);
    }
};

void label (juce::Label& component, const juce::String& text, juce::Component& parent) {
    component.setText (text, juce::dontSendNotification);
    component.setColour (juce::Label::textColourId, ink);
    component.setJustificationType (juce::Justification::centred);
    parent.addAndMakeVisible (component);
}

void leaveKeyboardWithHost (juce::Component& component) {
    component.setWantsKeyboardFocus (false);
    component.setMouseClickGrabsKeyboardFocus (false);
    for (auto* child : component.getChildren()) leaveKeyboardWithHost (*child);
}

void rotary (juce::Slider& slider, double minimum, double maximum, double initial, juce::Component& parent) {
    slider.setSliderStyle (juce::Slider::RotaryHorizontalVerticalDrag);
    slider.setTextBoxStyle (juce::Slider::TextBoxBelow, false, 48, 18);
    slider.setRange (minimum, maximum, 1);
    slider.setValue (initial, juce::dontSendNotification);
    slider.setColour (juce::Slider::rotarySliderFillColourId, legendOrange);
    slider.setColour (juce::Slider::rotarySliderOutlineColourId, border);
    slider.setColour (juce::Slider::thumbColourId, orange);
    parent.addAndMakeVisible (slider);
}
}

struct SliderRhythmMidiEditor::LookAndFeelResources {
    DrumMachineLookAndFeel main;
    CompactButtonLookAndFeel compactButton;
    PatternFaderLookAndFeel patternFader;
};

class SliderRhythmMidiEditor::TrackStrip final : public juce::Component {
public:
    std::function<bool(int, SliderRhythmMidiProcessor::Control)> onControlLearn;
    class HoldButton final : public LearnableButton, private juce::Timer {
    public:
        std::function<void()> shortPress, longPress;
        HoldButton() : LearnableButton ("M / S") {
            onClick = [this] { if (! held && shortPress) shortPress(); held = false; };
        }
        void mouseDown (const juce::MouseEvent& event) override {
            held = false;
            LearnableButton::mouseDown (event);
            if (! isLearningPress() && event.mods.isLeftButtonDown()) startTimer (1500);
        }
        void mouseUp (const juce::MouseEvent& event) override {
            stopTimer();
            LearnableButton::mouseUp (event);
        }
    private:
        void timerCallback() override { stopTimer(); held = true; if (longPress) longPress(); }
        bool held = false;
    };

    TrackStrip (SliderRhythmMidiProcessor& owner, int number, std::shared_ptr<LookAndFeelResources> styles)
        : processor (owner), index (number), lookAndFeel (std::move (styles)) {
        label (title, "", *this); label (velocityCaption, "VELOCITY", *this); label (grooveCaption, "TRACK SWING %", *this);
        label (noteCaption, "MIDI NOTE", *this); label (channelCaption, "CH", *this);
        label (lengthCaption, "LENGTH", *this); label (modCaption, "MOD AMT", *this);
        rotary (velocity, 1, 127, 100, *this); rotary (groove, 0, 100, 50, *this);
        rotary (note, 0, 127, 36, *this); rotary (channel, 1, 16, 10, *this);
        rotary (modAmount, 0, 100, 50, *this); rotary (length, 1, 64, 16, *this);
        grid.setTooltip ("Set total steps without changing the duration of each step");

        slot.interceptLearn = [this] { return intercept (SliderRhythmMidiProcessor::slot); };
        velocity.interceptLearn = [this] { return intercept (SliderRhythmMidiProcessor::velocity); };
        groove.interceptLearn = [this] { return intercept (SliderRhythmMidiProcessor::groove); };
        note.interceptLearn = [this] { return intercept (SliderRhythmMidiProcessor::note); };
        channel.interceptLearn = [this] { return intercept (SliderRhythmMidiProcessor::channel); };
        modAmount.interceptLearn = [this] { return intercept (SliderRhythmMidiProcessor::modAmount); };
        length.interceptLearn = [this] { return intercept (SliderRhythmMidiProcessor::length); };
        grid.interceptLearn = [this] { return intercept (SliderRhythmMidiProcessor::grid); };
        mod.interceptLearn = [this] { return intercept (SliderRhythmMidiProcessor::modMode); };
        muteSolo.interceptLearn = [this] { return intercept (SliderRhythmMidiProcessor::mute); };

        slot.setSliderStyle (juce::Slider::LinearVertical);
        slot.setLookAndFeel (&lookAndFeel->patternFader);
        slot.setTextBoxStyle (juce::Slider::TextBoxBelow, false, 44, 18);
        slot.setRange (0, 13, 1);slot.setColour (juce::Slider::thumbColourId, orange);
        addAndMakeVisible (slot);
        for (int i = 0; i < 5; ++i) {
            rateButtons[static_cast<size_t> (i)].setButtonText (rateLabels[static_cast<size_t> (i)]);
            rateButtons[static_cast<size_t> (i)].setLookAndFeel (&lookAndFeel->compactButton);
            rateButtons[static_cast<size_t> (i)].interceptLearn = [this] { return intercept (SliderRhythmMidiProcessor::rate); };
            addAndMakeVisible (rateButtons[static_cast<size_t> (i)]);
            rateButtons[static_cast<size_t> (i)].onClick = [this, i] {
                processor.setHostParamValue (index, "rate", static_cast<float> (i));
                refresh();
            };
        }
        addAndMakeVisible (mod);addAndMakeVisible (muteSolo);addAndMakeVisible (patternName);addAndMakeVisible (grid);
        mod.onClick = [this] {
            const auto current = processor.snapshot();
            SliderRhythmMidiProcessor::StateOp op;
            op.kind = SliderRhythmMidiProcessor::OpKind::setModShape;
            op.track = index;
            op.arg0 = (static_cast<int> (current->sequence.tracks[static_cast<size_t> (index)].modShape) + 1)
                      % static_cast<int> (sliderseq::ModShape::count);
            processor.applyUiOp (op);
            refresh();
        };
        muteSolo.shortPress = [this] {
            const auto current = processor.snapshot();
            const auto& t = current->sequence.tracks[static_cast<size_t> (index)];
            if (t.solo) processor.setHostParamValue (index, "solo", 0.0f);
            else processor.setHostParamValue (index, "mute", t.muted ? 0.0f : 1.0f);
            refresh();
        };
        muteSolo.longPress = [this] {
            processor.soloTrackExclusive (index);
            refresh();
        };
        for (const auto gridSize : { 16, 12, 32, 48, 64 }) grid.addItem (juce::String (gridSize), gridSize);

        slot.onValueChange = [this] {
            processor.setHostParamValue (index, "slot", static_cast<float> (slot.getValue()));
            refresh();
        };
        velocity.onValueChange = [this] {
            processor.setHostParamValue (index, "velocity", static_cast<float> (velocity.getValue()));
        };
        groove.onValueChange = [this] {
            processor.setHostParamValue (index, "groove", static_cast<float> (groove.getValue()));
        };
        note.onValueChange = [this] {
            SliderRhythmMidiProcessor::StateOp op;
            op.kind = SliderRhythmMidiProcessor::OpKind::setMidiNote;
            op.track = index;
            op.arg0 = static_cast<int> (note.getValue());
            processor.applyUiOp (op);
        };
        channel.onValueChange = [this] {
            SliderRhythmMidiProcessor::StateOp op;
            op.kind = SliderRhythmMidiProcessor::OpKind::setMidiChannel;
            op.track = index;
            op.arg0 = static_cast<int> (channel.getValue());
            processor.applyUiOp (op);
        };
        modAmount.onValueChange = [this] {
            processor.setHostParamValue (index, "mod_amt", static_cast<float> (modAmount.getValue()));
        };
        length.onValueChange = [this] {
            const auto current = processor.snapshot();
            const auto& t = current->sequence.tracks[static_cast<size_t> (index)];
            SliderRhythmMidiProcessor::StateOp op;
            op.kind = SliderRhythmMidiProcessor::OpKind::setPatternLength;
            op.track = index;
            op.slotIndex = sliderseq::resolveEditingPatternIndex (t);
            op.arg0 = static_cast<int> (length.getValue());
            processor.applyUiOp (op);
        };
        grid.onChange = [this] {
            const auto current = processor.snapshot();
            const auto& t = current->sequence.tracks[static_cast<size_t> (index)];
            SliderRhythmMidiProcessor::StateOp op;
            op.kind = SliderRhythmMidiProcessor::OpKind::resizePattern;
            op.track = index;
            op.slotIndex = sliderseq::resolveEditingPatternIndex (t);
            op.arg0 = grid.getSelectedId();
            processor.applyUiOp (op);
            refresh();
        };
        patternName.onClick = [this] { showPatternMenu(); };
        patternName.setTooltip ("Load a beat or save this slot as a preset");
        for (int i=0;i<64;++i) {
            steps[static_cast<size_t> (i)] = std::make_unique<juce::TextButton> ("");
            auto& button = *steps[static_cast<size_t> (i)];
            button.setClickingTogglesState (false);
            button.onClick = [this,i] {
                const auto current = processor.snapshot();
                const auto& t = current->sequence.tracks[static_cast<size_t> (index)];
                const bool bit = t.patterns[static_cast<size_t> (sliderseq::resolveEditingPatternIndex (t))].steps[static_cast<size_t> (i)];
                SliderRhythmMidiProcessor::StateOp op;
                op.kind = SliderRhythmMidiProcessor::OpKind::setStep;
                op.track = index;
                op.slotIndex = sliderseq::resolveEditingPatternIndex (t);
                op.arg0 = i;
                op.barg = ! bit;
                processor.applyUiOp (op);
                refresh();
            };
            addAndMakeVisible (button);
        }
        refresh();
    }

    ~TrackStrip() override {
        if (activeSaveDialog != nullptr)
            activeSaveDialog->exitModalState (0);
        slot.setLookAndFeel (nullptr);
        for (auto& button : rateButtons)
            button.setLookAndFeel (nullptr);
    }

    void refresh() {
        const auto state = processor.snapshot();
        const auto& track = state->sequence.tracks[static_cast<size_t> (index)];
        const int editingIndex = sliderseq::resolveEditingPatternIndex (track);
        const auto& pattern = track.patterns[static_cast<size_t> (editingIndex)];
        title.setText (juce::String (track.name) + " / " + juce::String (index+1), juce::dontSendNotification);
        velocity.setValue (track.velocity, juce::dontSendNotification);groove.setValue (track.groove, juce::dontSendNotification);
        note.setValue (track.midiNote, juce::dontSendNotification);channel.setValue (track.midiChannel, juce::dontSendNotification);
        modAmount.setValue (track.modAmount, juce::dontSendNotification);
        length.setRange (1, std::max (2, pattern.grid), 1);
        length.setEnabled (pattern.grid > 1);
        length.setValue (pattern.length, juce::dontSendNotification);
        const int first = sliderseq::trackMinSlot (track.bottomMode);
        const int last = sliderseq::trackMaxSlot (track.activeZones, track.topMode);
        slot.setEnabled (first < last);
        slot.getProperties().set ("topZone", track.topMode != sliderseq::EndZoneMode::off);
        slot.setRange (first, std::max (first + 1, last), 1);
        slot.setValue (track.slot, juce::dontSendNotification);
        grid.setSelectedId (pattern.grid, juce::dontSendNotification);
        patternName.setButtonText (juce::String (editingIndex + 1) + "  " + juce::String (pattern.name) + "  ▾");
        for (int i=0;i<5;++i) rateButtons[static_cast<size_t> (i)].setColour (juce::TextButton::buttonColourId, std::abs(track.rate-rates[static_cast<size_t> (i)])<1e-6 ? orange : key);
        mod.setButtonText ("MOD: " + juce::String (sliderseq::modShapeLabel (track.modShape)));
        muteSolo.setButtonText (track.solo ? "SOLO" : track.muted ? "MUTE" : "M / S");
        muteSolo.setColour (juce::TextButton::buttonColourId, track.solo ? soloAmber : track.muted ? muteRed : key);
        for (int i=0;i<64;++i) {
            auto& button=*steps[static_cast<size_t> (i)];
            button.setEnabled (i<pattern.grid);
            const bool enabled = pattern.steps[static_cast<size_t> (i)];
            const bool downbeat = i % std::max (1, pattern.subdivision / 4) == 0;
            button.setColour (juce::TextButton::buttonColourId, enabled ? orange : downbeat ? key.darker (.15f) : key);
            button.setAlpha (i >= pattern.length ? .35f : 1.0f);
        }
    }

    void paint (juce::Graphics& g) override {
        g.setColour (panel);g.fillRoundedRectangle (getLocalBounds().toFloat().reduced (3), 12);
        g.setColour (border);g.drawRoundedRectangle (getLocalBounds().toFloat().reduced (3), 12, 1);
    }

    void resized() override {
        const int w = getWidth(), usable = w - 16;
        title.setFont (juce::Font (juce::FontOptions (12.0f, juce::Font::bold)));
        title.setBounds (8, 8, usable, 28);
        const int knobWidth = usable / 2;
        velocityCaption.setBounds (8, 38, knobWidth, 17);
        grooveCaption.setBounds (8 + knobWidth, 38, usable - knobWidth, 17);
        velocity.setBounds (8 + (knobWidth - 80) / 2, 55, 80, 76);
        groove.setBounds (8 + knobWidth + (usable - knobWidth - 80) / 2, 55, 80, 76);
        slot.setBounds ((w - 96) / 2, 133, 96, 176);
        const int rateGap = 3, rateWidth = (usable - 4 * rateGap) / 5;
        for (int i = 0; i < 5; ++i)
            rateButtons[static_cast<size_t> (i)].setBounds (8 + i * (rateWidth + rateGap), 316, rateWidth, 28);
        mod.setBounds (8, 354, usable, 30);
        const int controlColumn = usable / 3;
        modCaption.setBounds (8, 389, controlColumn, 16);
        noteCaption.setBounds (8 + 2 * controlColumn, 389, usable - 2 * controlColumn, 16);
        modAmount.setBounds (8 + (controlColumn - 58) / 2, 405, 58, 68);
        muteSolo.setBounds (8 + controlColumn + (controlColumn - 54) / 2, 417, 54, 36);
        note.setBounds (8 + 2 * controlColumn + (usable - 2 * controlColumn - 58) / 2, 405, 58, 68);
        channelCaption.setBounds (8, 477, controlColumn, 17);
        lengthCaption.setBounds (8 + controlColumn, 477, controlColumn, 17);
        channel.setBounds (8 + (controlColumn - 54) / 2, 495, 54, 64);
        length.setBounds (8 + controlColumn + (controlColumn - 54) / 2, 495, 54, 64);
        grid.setBounds (8 + 2 * controlColumn, 503, usable - 2 * controlColumn, 26);
        patternName.setBounds (8, 560, usable, 25);
        const int stepGap = 2, stepWidth = (usable - 15 * stepGap) / 16;
        for (int i = 0; i < 64; ++i)
            steps[static_cast<size_t> (i)]->setBounds (8 + (i % 16) * (stepWidth + stepGap), 594 + (i / 16) * 17, stepWidth, 14);
    }

private:
    bool intercept (SliderRhythmMidiProcessor::Control control) {
        return onControlLearn && onControlLearn (index, control);
    }
    void setTrack (const std::function<void(sliderseq::Track&)>& change) {
        processor.edit ([this,&change] (auto& s) { change (s.sequence.tracks[static_cast<size_t> (index)]); });
    }
    void showPatternMenu() {
        const auto state = processor.snapshot();
        const auto& track = state->sequence.tracks[static_cast<size_t> (index)];
        const int targetSlot = sliderseq::resolveEditingPatternIndex (track);
        auto current = track.patterns[static_cast<size_t> (targetSlot)];
        const auto destination = patternpresets::trackFolder (juce::String (track.name), index);

        juce::PopupMenu menu;
        menu.addItem (1, "Save Current Beat As...");
        menu.addItem (2, "Export This Track as MIDI...");
        menu.addItem (3, "Export All Audible Tracks as MIDI...");
        menu.addSeparator();

        std::vector<sliderseq::Pattern> choices;
        const auto addChoice = [&choices] (juce::PopupMenu& section, const sliderseq::Pattern& beat) {
            choices.push_back (beat);
            section.addItem (static_cast<int> (choices.size()) + 3, juce::String (beat.name));
        };

        juce::PopupMenu factory;
        static const auto defaults = sliderseq::makeDefaultState();
        for (size_t voice = 0; voice < 4; ++voice) {
            juce::PopupMenu beats;
            for (const auto& beat : defaults.tracks[voice].patterns)
                addChoice (beats, beat);
            factory.addSubMenu (juce::String (defaults.tracks[voice].name), beats);
        }
        menu.addSubMenu ("Factory Beats", factory);

        juce::PopupMenu user;
        const auto addSavedGroup = [&] (const juce::String& title, const juce::File& directory) {
            juce::PopupMenu beats;
            for (const auto& beat : patternpresets::load (directory))
                addChoice (beats, beat);
            if (beats.getNumItems() > 0)
                user.addSubMenu (title, beats);
        };

        const auto root = patternpresets::folder();
        auto groups = root.findChildFiles (juce::File::findDirectories, false);
        std::sort (groups.begin(), groups.end(), [] (const auto& a, const auto& b) {
            return a.getFileName().compareNatural (b.getFileName()) < 0;
        });
        for (const auto& group : groups)
            addSavedGroup (group.getFileName(), group);
        addSavedGroup ("Unsorted (older presets)", root);
        menu.addSubMenu ("My Beats", user, user.getNumItems() > 0);

        juce::Component::SafePointer<TrackStrip> safe (this);
        auto sharedLnf = lookAndFeel;
        menu.setLookAndFeel (&sharedLnf->main);
        menu.showMenuAsync (juce::PopupMenu::Options().withTargetComponent (&patternName),
                            [safe, sharedLnf, targetSlot, destination, current = std::move (current), choices = std::move (choices)] (int result) {
            if (safe == nullptr || result == 0)
                return;
            if (result == 1)
                safe->saveBeatAs (targetSlot, current, destination);
            else if (result == 2 || result == 3)
                safe->exportMidi (result == 2 ? safe->index : -1);
            else
                safe->loadBeat (targetSlot, choices[static_cast<size_t> (result - 4)]);
        });
    }

    void exportMidi (int trackIndex) {
        const auto snapshot = processor.snapshot();
        const auto bpm = processor.getLastKnownBpm();
        const auto numerator = processor.getLastTimeSigNumerator();
        const auto denominator = processor.getLastTimeSigDenominator();
        const auto start = processor.hasValidLoopRange() ? processor.getLastLoopStartTick() : 0.0;
        const auto name = trackIndex < 0 ? juce::String ("Kit") : "Track " + juce::String (trackIndex + 1);
        const auto file = juce::File::getSpecialLocation (juce::File::userDocumentsDirectory).getChildFile (name + ".mid");
        exportChooser = std::make_unique<juce::FileChooser> ("Export four bars of MIDI", file, "*.mid", true, false, this);
        exportChooser->launchAsync (juce::FileBrowserComponent::saveMode | juce::FileBrowserComponent::canSelectFiles
                                    | juce::FileBrowserComponent::warnAboutOverwriting,
            [snapshot, bpm, numerator, denominator, start, trackIndex] (const juce::FileChooser& chooser) {
                const auto path = chooser.getResult();
                if (path != juce::File {} && ! midiexporter::writeMidiFile (snapshot->sequence, path, 4, bpm,
                                                                           numerator, denominator, start, trackIndex))
                    juce::AlertWindow::showMessageBoxAsync (juce::MessageBoxIconType::WarningIcon,
                        "Could not export MIDI", "Check write access to the selected file.");
            });
    }

    void loadBeat (int targetSlot, const sliderseq::Pattern& beat) {
        setTrack ([targetSlot, &beat] (auto& track) {
            track.patterns[static_cast<size_t> (targetSlot)] = beat;
        });
        refresh();
    }

    void saveBeatAs (int targetSlot, sliderseq::Pattern beat, const juce::File& destination) {
        auto sharedLnf = lookAndFeel;
        auto dialog = std::make_unique<juce::AlertWindow> (
            "Save Beat Preset", "Name the beat from slot " + juce::String (targetSlot + 1) + ".",
            juce::MessageBoxIconType::NoIcon, this);
        dialog->setLookAndFeel (&sharedLnf->main);
        dialog->addTextEditor ("name", juce::String (beat.name), "Preset name");
        dialog->addButton ("Save", 1, juce::KeyPress (juce::KeyPress::returnKey));
        dialog->addButton ("Cancel", 0, juce::KeyPress (juce::KeyPress::escapeKey));
        juce::Component::SafePointer<juce::AlertWindow> window (dialog.release());
        activeSaveDialog = window;
        juce::Component::SafePointer<TrackStrip> safe (this);
        window->enterModalState (true, juce::ModalCallbackFunction::create (
            [safe, sharedLnf, window, targetSlot, destination, beat = std::move (beat)] (int result) mutable {
                if (window != nullptr)
                    window->setLookAndFeel (nullptr);
                if (safe == nullptr || window == nullptr || result != 1)
                    return;
                const auto name = window->getTextEditorContents ("name").trim().substring (0, 48);
                if (name.isEmpty())
                    return;
                beat.name = name.toStdString();
                if (! patternpresets::save (beat, destination)) {
                    juce::AlertWindow::showMessageBoxAsync (juce::MessageBoxIconType::WarningIcon,
                        "Could not save beat", "Check write access to the Pattern Presets folder.");
                    return;
                }
                safe->loadBeat (targetSlot, beat);
            }), true);
    }
    SliderRhythmMidiProcessor& processor;
    int index;
    std::shared_ptr<LookAndFeelResources> lookAndFeel;
    juce::Component::SafePointer<juce::AlertWindow> activeSaveDialog;
    std::unique_ptr<juce::FileChooser> exportChooser;
    juce::Label title,velocityCaption,grooveCaption,noteCaption,channelCaption,lengthCaption,modCaption;
    LearnableSlider velocity,groove,slot,note,channel,modAmount,length;
    std::array<LearnableButton,5> rateButtons;
    LearnableButton mod {"MOD"};
    HoldButton muteSolo;
    juce::TextButton patternName;
    LearnableComboBox grid;
    std::array<std::unique_ptr<juce::TextButton>,64> steps;
};

SliderRhythmMidiEditor::SliderRhythmMidiEditor (SliderRhythmMidiProcessor& owner)
    : AudioProcessorEditor (&owner), processor (owner), lookAndFeel (std::make_shared<LookAndFeelResources>()) {
    setLookAndFeel (&lookAndFeel->main);
    addAndMakeVisible (addTrack);addAndMakeVisible (removeTrack);addAndMakeVisible (learn);addAndMakeVisible (playbackMode);
    addAndMakeVisible (status);
    swing.setSliderStyle (juce::Slider::LinearHorizontal);
    swing.setTextBoxStyle (juce::Slider::TextBoxRight, false, 42, 18);
    swing.setRange (-100, 100, 1);
    swing.setTooltip ("Global Swing");
    swing.onValueChange = [this] { processor.setGlobalSwingValue (static_cast<int> (swing.getValue())); };
    addAndMakeVisible (swing);
    const auto presets = mappingpresets::factoryPresets();
    for (size_t i = 0; i < presets.size(); ++i)
        drumMap.addItem (juce::String (presets[i].name), static_cast<int> (i + 1));
    drumMap.setTextWhenNothingSelected ("LOAD MIDI MAP...");
    addAndMakeVisible (drumMap);
    drumMap.onChange = [this, presets] {
        const int selected = drumMap.getSelectedId() - 1;
        if (! juce::isPositiveAndBelow (selected, static_cast<int> (presets.size()))) return;
        processor.loadMappingPreset (presets[static_cast<size_t> (selected)]);
        rebuildStrips();
    };
    addAndMakeVisible (viewport);viewport.setScrollBarsShown (true, true);viewport.setViewedComponent (&stripContent, false);
    addTrack.onClick = [this] {
        SliderRhythmMidiProcessor::StateOp op;
        op.kind = SliderRhythmMidiProcessor::OpKind::setTrackCount;
        op.arg0 = std::min (sliderseq::maxTracks, processor.snapshot()->sequence.trackCount + 1);
        processor.applyUiOp (op);
        timerCallback();
    };
    removeTrack.onClick = [this] {
        SliderRhythmMidiProcessor::StateOp op;
        op.kind = SliderRhythmMidiProcessor::OpKind::setTrackCount;
        op.arg0 = std::max (1, processor.snapshot()->sequence.trackCount - 1);
        processor.applyUiOp (op);
        timerCallback();
    };
    learn.onClick = [this] {
        if (choosingLearnTarget || processor.getLearnTarget() >= 0) {
            choosingLearnTarget = false;
            processor.cancelMidiLearn();
        } else {
            choosingLearnTarget = true;
        }
        timerCallback();
    };
    playbackMode.onClick = [this] {
        SliderRhythmMidiProcessor::StateOp op;
        op.kind = SliderRhythmMidiProcessor::OpKind::setPlaybackMode;
        op.arg0 = static_cast<int> (processor.snapshot()->playbackMode == sliderseq::PlaybackMode::thru
                                    ? sliderseq::PlaybackMode::gen : sliderseq::PlaybackMode::thru);
        processor.applyUiOp (op);
        timerCallback();
    };
    setResizable (true, true);
    setResizeLimits (minWindowWidth, 420, maxWindowWidth, 1000);
    rebuildStrips();
    startTimerHz (30);
}

SliderRhythmMidiEditor::~SliderRhythmMidiEditor() {
    stopTimer();
    strips.clear();
    stripContent.removeAllChildren();
    viewport.setViewedComponent (nullptr, false);
    setLookAndFeel (nullptr);
}

void SliderRhythmMidiEditor::rebuildStrips() {
    // Capture state version before any strip reads a snapshot so concurrent hardware CC updates trigger a refresh.
    const uint64_t versionBeforeBuild = processor.stateVersion();
    stripContent.removeAllChildren();strips.clear();
    const bool firstLayout = shownTrackCount == 0;
    shownTrackCount=processor.snapshot()->sequence.trackCount;
    for (int i=0;i<shownTrackCount;++i) {
        auto strip=std::make_unique<TrackStrip> (processor, i, lookAndFeel);
        strip->onControlLearn = [editor = juce::Component::SafePointer<SliderRhythmMidiEditor> (this)]
                                (int track, SliderRhythmMidiProcessor::Control control) {
            if (editor == nullptr || (! editor->choosingLearnTarget && editor->processor.getLearnTarget() < 0))
                return false;
            if (track < editor->processor.snapshot()->sequence.trackCount) {
                editor->choosingLearnTarget = false;
                editor->processor.armMidiLearn (track, control);
            }
            return true;
        };
        stripContent.addAndMakeVisible (*strip);strips.push_back (std::move (strip));
    }
    leaveKeyboardWithHost (*this);
    const auto& displays = juce::Desktop::getInstance().getDisplays();
    const auto* display = firstLayout ? displays.getPrimaryDisplay()
                                      : displays.getDisplayForRect (getScreenBounds());
    const int widthLimit = display != nullptr
        ? std::clamp (static_cast<int> (display->userBounds.getWidth()) - 32, minWindowWidth, maxWindowWidth)
        : maxWindowWidth;
    const int width = std::clamp (shownTrackCount * trackWidth + windowGutter,
                                  minWindowWidth, widthLimit);
    const int height = firstLayout ? trackHeight + windowChromeHeight : getHeight();
    setSize (width, height);
    resized();
    lastSeenVersion = versionBeforeBuild;
}

void SliderRhythmMidiEditor::timerCallback() {
    const uint64_t currentVersion = processor.stateVersion();
    const bool stateChanged = currentVersion != lastSeenVersion || processor.hasPendingHostOrAudioChanges();
    if (stateChanged)
        processor.syncAudioCcToApvts();
    const auto state = processor.snapshot();
    if (shownTrackCount != state->sequence.trackCount) {
        rebuildStrips();
    } else if (stateChanged) {
        for (auto& strip : strips) strip->refresh();
        lastSeenVersion = state->snapshotVersion;
    }
    swing.setValue (state->sequence.globalSwing, juce::dontSendNotification);
    const int armedTarget = processor.getLearnTarget();
    const bool armed = armedTarget >= 0;
    const juce::String learnedControl = armed ? SliderRhythmMidiProcessor::controlDisplayName (
        static_cast<SliderRhythmMidiProcessor::Control> (armedTarget % SliderRhythmMidiProcessor::controlCount)) : "";
    const juce::String transport = processor.isHostRecording() ? "HOST RECORDING" : processor.isHostPlaying() ? "HOST PLAYING" : processor.hasHostPosition() ? "HOST STOPPED" : "Waiting for host transport";
    status.setText (choosingLearnTarget ? "Click a control on any track" : armed ? "Track " + juce::String (armedTarget / SliderRhythmMidiProcessor::controlCount + 1) + " / " + learnedControl + ": move a MIDI CC" : state->playRecordedMidi ? "PLAY RECORDED MIDI" : transport + " | OUT " + juce::String (processor.generatedNoteCount()), juce::dontSendNotification);
    learn.setButtonText (choosingLearnTarget || armed ? "CANCEL LEARN" : "MIDI LEARN");
    learn.setColour (juce::TextButton::buttonColourId, choosingLearnTarget || armed ? orange : key);
    playbackMode.setButtonText (state->playRecordedMidi ? "PLAY RECORDED MIDI" : "LIVE GENERATE");
    playbackMode.setColour (juce::TextButton::buttonColourId, state->playRecordedMidi ? orange : key);
}

void SliderRhythmMidiEditor::paint (juce::Graphics& g) {
    g.fillAll (chassis);
    g.setColour (orange);
    g.fillRect (12, 70, getWidth() - 24, 3);
    g.setColour (ink);g.setFont (juce::FontOptions (24.0f,juce::Font::bold));
    g.drawText ("SLIDER RHYTHM MIDI",18,8,350,36,juce::Justification::centredLeft);
    g.setFont (juce::FontOptions (12.0f));
    g.drawText ("AU MIDI FX  |  VST3 MIDI Out",20,43,166,22,juce::Justification::centredLeft);
    g.drawText ("SWING", 190, 43, 48, 22, juce::Justification::centredRight);
}

void SliderRhythmMidiEditor::resized() {
    swing.setBounds (238, 45, 130, 21);
    addTrack.setBounds (380, 14, 95, 28);
    removeTrack.setBounds (480, 14, 95, 28);
    learn.setBounds (590, 14, 165, 28);
    playbackMode.setBounds (765, 14, 205, 28);
    drumMap.setBounds (380, 47, 355, 21);
    status.setBounds (745, 47, getWidth() - 755, 21);
    viewport.setBounds (windowGutter / 2, 77, getWidth() - windowGutter, getHeight() - windowChromeHeight);

    if (shownTrackCount == 0)
        return;

    int available = viewport.getWidth();
    if (viewport.getHeight() < trackHeight)
        available -= viewport.getScrollBarThickness();
    const int stripWidth = std::max (190, std::min (trackWidth, available / shownTrackCount));
    stripContent.setSize (shownTrackCount * stripWidth, trackHeight);
    for (size_t i = 0; i < strips.size(); ++i)
        strips[i]->setBounds (static_cast<int> (i) * stripWidth, 0, stripWidth, trackHeight);
}
