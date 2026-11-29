#pragma once

#include "Controls.h"
#include "../ThemePalette.h"
#include "../PluginProcessor.h"
#include <juce_gui_basics/juce_gui_basics.h>
#include <vector>

namespace sliderui {

// Inspectable in-editor MIDI Mapping Table & Learn Settings overlay:
// separates runtime "Pad Control Active" from "Note Learn Mode", lists all active bindings with per-row Unbind,
// and preserves existing BindingRow buttons across unrelated host parameter refreshes.
class MidiMapPanel final : public juce::Component {
public:
    std::function<void()> onClose;
    std::function<void()> onChanged;

    MidiMapPanel (SliderRhythmMidiProcessor& procIn, slidertheme::ThemeLookAndFeel& lnfIn)
        : processor (procIn), lnf (lnfIn), closeBtn (glyphs::Kind::closeCross, "Close MIDI Map") {
        setOpaque (true);
        setLookAndFeel (&lnf);

        padControlBtn.getProperties().set ("style", "command");
        padControlBtn.setTooltip ("Enable or disable runtime triggering of already-learned MIDI Note pad bindings without forgetting them");
        padControlBtn.onClick = [this] {
            processor.setPadControlEnabled (! processor.isPadControlEnabled());
            refreshFromProcessor();
            if (onChanged) onChanged();
        };
        addAndMakeVisible (padControlBtn);

        noteLearnBtn.getProperties().set ("style", "command");
        noteLearnBtn.setTooltip ("Allow incoming MIDI Note On messages to bind during MIDI Learn (Mute/Solo/Slot/Rate/Mod)");
        noteLearnBtn.onClick = [this] {
            processor.setNoteLearnEnabled (! processor.isNoteLearnEnabled());
            refreshFromProcessor();
            if (onChanged) onChanged();
        };
        addAndMakeVisible (noteLearnBtn);

        triggerModeBtn.getProperties().set ("style", "command");
        triggerModeBtn.setTooltip ("Mode for newly learned Mute/Solo bindings: TGL (press toggles) or HLD (momentary while held)");
        triggerModeBtn.onClick = [this] {
            const auto next = processor.getLearnTriggerMode() == SliderRhythmMidiProcessor::TriggerMode::toggle
                ? SliderRhythmMidiProcessor::TriggerMode::momentary
                : SliderRhythmMidiProcessor::TriggerMode::toggle;
            processor.setLearnTriggerMode (next);
            refreshFromProcessor();
            if (onChanged) onChanged();
        };
        addAndMakeVisible (triggerModeBtn);

        clearAllBtn.getProperties().set ("style", "command");
        clearAllBtn.setButtonText ("CLEAR ALL");
        clearAllBtn.setTooltip ("Clear all MIDI CC and Note bindings (Undoable)");
        clearAllBtn.onClick = [this] {
            processor.clearAllBindings();
            refreshFromProcessor();
            if (onChanged) onChanged();
        };
        addAndMakeVisible (clearAllBtn);

        closeBtn.setTooltip ("Close MIDI Map");
        closeBtn.onClick = [this] { if (onClose) onClose(); };
        addAndMakeVisible (closeBtn);

        viewport.setScrollBarsShown (true, false);
        viewport.setScrollBarThickness (10);
        viewport.setViewedComponent (&rowsContainer, false);
        addAndMakeVisible (viewport);
        disableKeyboardFocusTree (*this);
    }

    bool keyPressed (const juce::KeyPress&) override { return false; }
    bool keyStateChanged (bool) override { return false; }

    ~MidiMapPanel() override {
        viewport.setViewedComponent (nullptr, false);
        setLookAndFeel (nullptr);
    }

    void refreshFromProcessor() {
        const auto snap = processor.snapshot();
        const auto& p = lnf.currentPalette();

        const bool padOn = processor.isPadControlEnabled();
        padControlBtn.setButtonText (padOn ? "PADS: ON" : "PADS: OFF");
        padControlBtn.getProperties().set ("statusLed", static_cast<int64_t> ((padOn ? p.cyan : p.mutedInk).getARGB()));
        padControlBtn.setColour (juce::TextButton::textColourOffId, padOn ? p.ink : p.mutedInk);

        const bool noteOn = processor.isNoteLearnEnabled();
        noteLearnBtn.setButtonText (noteOn ? "LEARN NOTES: ON" : "LEARN NOTES: OFF");
        noteLearnBtn.getProperties().set ("statusLed", static_cast<int64_t> ((noteOn ? p.orange : p.mutedInk).getARGB()));
        noteLearnBtn.setColour (juce::TextButton::textColourOffId, noteOn ? p.ink : p.mutedInk);

        const bool isTgl = processor.getLearnTriggerMode() == SliderRhythmMidiProcessor::TriggerMode::toggle;
        triggerModeBtn.setButtonText (isTgl ? "BTN MODE: TGL" : "BTN MODE: HLD");
        triggerModeBtn.setColour (juce::TextButton::textColourOffId, p.ink);

        clearAllBtn.setColour (juce::TextButton::textColourOffId, p.mutedInk);
        closeBtn.setColour (juce::TextButton::textColourOffId, p.ink);

        // Compute current row descriptors first and rebuild child BindingRow components ONLY when bindings or labels actually changed,
        // so ongoing host parameter automation never destroys an UNBIND button mid-click!
        std::vector<RowDesc> nextDescs;
        const auto dotSep = juce::String::fromUTF8 (" \xc2\xb7 ");
        for (int t = 0; t < snap->sequence.trackCount; ++t) {
            const auto& tr = snap->sequence.tracks[static_cast<size_t> (t)];
            for (int c = 0; c < SliderRhythmMidiProcessor::controlCount; ++c) {
                const auto& b = snap->bindings[static_cast<size_t> (t)][static_cast<size_t> (c)];
                if (b.cc < 0 || b.channel < 1) continue;
                const auto ctrl = static_cast<SliderRhythmMidiProcessor::Control> (c);
                const juce::String targetLabel = (ctrl == SliderRhythmMidiProcessor::globalSwing)
                    ? ("GLOBAL" + dotSep + "Global Swing")
                    : ("T" + juce::String (t + 1).paddedLeft ('0', 2) + " " + juce::String (tr.name)
                       + dotSep + juce::String (SliderRhythmMidiProcessor::controlDisplayName (ctrl)));
                const juce::String kindStr = (b.kind == SliderRhythmMidiProcessor::BindingKind::cc)
                    ? ("CC " + juce::String (b.cc))
                    : ("NOTE " + slidertheme::midiNoteName (b.cc) + " (" + juce::String (b.cc) + ")");
                const juce::String modeStr = (ctrl == SliderRhythmMidiProcessor::mute || ctrl == SliderRhythmMidiProcessor::solo)
                    ? (b.triggerMode == SliderRhythmMidiProcessor::TriggerMode::momentary ? (dotSep + "HLD") : (dotSep + "TGL"))
                    : juce::String {};
                const juce::String sourceLabel = "CH " + juce::String (b.channel) + dotSep + kindStr + modeStr;
                nextDescs.push_back ({ t, ctrl, targetLabel, sourceLabel });
            }
        }

        if (nextDescs != lastRowDescs) {
            lastRowDescs = nextDescs;
            rows.clear();
            rowsContainer.removeAllChildren();
            for (const auto& d : lastRowDescs) {
                auto row = std::make_unique<BindingRow> (d.targetLabel, d.sourceLabel, lnf);
                const int t = d.track;
                const auto ctrl = d.ctrl;
                row->onUnbind = [this, t, ctrl] {
                    processor.clearBinding (t, ctrl);
                    juce::Component::SafePointer<MidiMapPanel> safe (this);
                    juce::MessageManager::callAsync ([safe] {
                        if (safe == nullptr) return;
                        safe->refreshFromProcessor();
                        if (safe->onChanged) safe->onChanged();
                    });
                };
                rowsContainer.addAndMakeVisible (*row);
                rows.push_back (std::move (row));
            }
            bindingCount = static_cast<int> (rows.size());
            clearAllBtn.setEnabled (bindingCount > 0);
            resized();
        } else {
            for (auto& r : rows) r->refreshTheme();
        }
        repaint();
    }

    void paint (juce::Graphics& g) override {
        const auto& p = lnf.currentPalette();
        g.fillAll (p.chassis);
        g.setColour (p.panelWell);
        g.fillRect (0, 0, getWidth(), 40);
        g.setColour (p.hairline);
        g.drawHorizontalLine (40, 0.0f, static_cast<float> (getWidth()));
        g.drawHorizontalLine (78, 0.0f, static_cast<float> (getWidth()));
        g.drawRect (getLocalBounds(), 1);

        g.setFont (lnf.fontTitle());
        g.setColour (p.ink);
        g.drawText ("MIDI MAPPINGS (" + juce::String (bindingCount) + ")", 14, 0, 260, 40, juce::Justification::centredLeft);

        if (bindingCount == 0) {
            g.setFont (lnf.fontControl());
            g.setColour (p.mutedInk);
            g.drawText ("No hardware MIDI bindings yet. Click LEARN in the header, then click any control and move a CC or pad.",
                        viewport.getBounds().reduced (20), juce::Justification::centred, true);
        }
    }

    void resized() override {
        const int w = getWidth();
        const int h = getHeight();
        closeBtn.setBounds (w - 34, 8, 24, 24);
        clearAllBtn.setBounds (w - 130, 8, 88, 24);

        const int ty = 47;
        padControlBtn.setBounds (12, ty, 114, 24);
        noteLearnBtn.setBounds (134, ty, 152, 24);
        triggerModeBtn.setBounds (294, ty, 134, 24);

        viewport.setBounds (8, 84, std::max (100, w - 16), std::max (40, h - 92));
        const int rowW = std::max (100, viewport.getWidth() - (rows.size() * 30 > static_cast<size_t> (viewport.getHeight()) ? 12 : 0));
        int y = 0;
        for (auto& r : rows) {
            r->setBounds (0, y, rowW, 28);
            y += 30;
        }
        rowsContainer.setSize (rowW, std::max (viewport.getHeight(), y));
    }

private:
    struct RowDesc {
        int track = 0;
        SliderRhythmMidiProcessor::Control ctrl = SliderRhythmMidiProcessor::slot;
        juce::String targetLabel;
        juce::String sourceLabel;
        bool operator== (const RowDesc& o) const = default;
    };

    class BindingRow final : public juce::Component {
    public:
        std::function<void()> onUnbind;

        BindingRow (juce::String targetIn, juce::String sourceIn, slidertheme::ThemeLookAndFeel& lnfIn)
            : lnf (lnfIn), targetLabel (std::move (targetIn)), sourceLabel (std::move (sourceIn)) {
            unbindBtn.setLookAndFeel (&lnf);
            unbindBtn.getProperties().set ("style", "command");
            unbindBtn.setButtonText ("UNBIND");
            unbindBtn.onClick = [this] { if (onUnbind) onUnbind(); };
            addAndMakeVisible (unbindBtn);
            disableKeyboardFocusTree (*this);
            refreshTheme();
        }

        ~BindingRow() override { unbindBtn.setLookAndFeel (nullptr); }

        void refreshTheme() {
            unbindBtn.setColour (juce::TextButton::textColourOffId, lnf.currentPalette().ink);
            repaint();
        }

        void paint (juce::Graphics& g) override {
            const auto& p = lnf.currentPalette();
            g.setColour (p.panelWell);
            g.fillRoundedRectangle (getLocalBounds().toFloat(), 2.0f);
            g.setColour (p.hairline);
            g.drawRoundedRectangle (getLocalBounds().toFloat().reduced (0.5f), 2.0f, 1.0f);

            const int midX = std::max (140, (getWidth() - 80) * 55 / 100);
            g.setFont (lnf.fontControl());
            g.setColour (p.ink);
            g.drawFittedText (targetLabel, 10, 0, midX - 16, getHeight(), juce::Justification::centredLeft, 1, 0.85f);
            g.setColour (p.cyan);
            g.drawFittedText (sourceLabel, midX, 0, std::max (60, getWidth() - midX - 78), getHeight(),
                              juce::Justification::centredLeft, 1, 0.85f);
        }

        void resized() override {
            unbindBtn.setBounds (getWidth() - 72, 3, 66, getHeight() - 6);
        }

    private:
        slidertheme::ThemeLookAndFeel& lnf;
        juce::String targetLabel;
        juce::String sourceLabel;
        juce::TextButton unbindBtn;
    };

    SliderRhythmMidiProcessor& processor;
    slidertheme::ThemeLookAndFeel& lnf;
    int bindingCount = 0;
    juce::TextButton padControlBtn, noteLearnBtn, triggerModeBtn, clearAllBtn;
    GlyphButton closeBtn;
    juce::Viewport viewport;
    juce::Component rowsContainer;
    std::vector<RowDesc> lastRowDescs;
    std::vector<std::unique_ptr<BindingRow>> rows;
};

} // namespace sliderui
