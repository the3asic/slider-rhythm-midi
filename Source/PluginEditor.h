#pragma once

#include "StudioTheme.h"
#include "MappingPresets.h"
#include "PluginProcessor.h"
#include "UiPreferences.h"
#include "ui/Controls.h"
#include "ui/MacroEditorPopover.h"
#include "ui/MidiMapDialog.h"
#include "ui/NotePickerPopover.h"
#include "ui/Scopes.h"
#include "ui/SlotMapPopover.h"
#include "ui/TrackInspectorPanel.h"
#include <juce_gui_basics/juce_gui_basics.h>
#include <memory>
#include <optional>
#include <vector>

class SliderRhythmMidiEditor final : public juce::AudioProcessorEditor,
                                     private juce::Timer {
public:
    explicit SliderRhythmMidiEditor (SliderRhythmMidiProcessor&);
    ~SliderRhythmMidiEditor() override;
    void paint (juce::Graphics&) override;
    void resized() override;
    bool keyPressed (const juce::KeyPress&) override { return false; }
    bool keyStateChanged (bool) override { return false; }

    // Public helpers for automated UI verification & host integration.
    int getFocusedTrackIndex() const noexcept;
    void setFocusedTrackIndex (int trackIndex);
    std::unique_ptr<sliderui::NotePickerPopover> createNotePickerForTrack (int trackIndex);
    std::unique_ptr<sliderui::MacroEditorPopover> createMacroEditorForTrack (int trackIndex);
    std::unique_ptr<sliderui::SlotMapPopover> createSlotMapForTrack (int trackIndex);

private:
    class RootCanvas;
    class TrackStrip;
    class FloatingPopoverFrame;
    struct SharedAppState;

    enum class ActivePopoverKind { none, notePicker, macroEditor, slotMap };

    void timerCallback() override;
    void mouseDown (const juce::MouseEvent& event) override;
    void syncStripCount (const SliderRhythmMidiProcessor::Snapshot& snap);
    void scheduleAsyncRefresh();
    void applyThemeAndScale (bool resizeWindow);
    void refreshHeaderState (const SliderRhythmMidiProcessor::Snapshot& state);
    void refreshHeaderStatusText (bool allThru);
    void showTransientNotice (const juce::String& text);
    void showAnchoredWarning (const juce::String& title, const juce::String& body);
    void showMappingPresetMenu();
    void stepMappingPreset (int delta);
    void saveActiveMappingPreset();
    void saveMappingPresetDialog (bool forceSaveAs);
    void showSettingsMenu();
    void showExportMenu();
    void toggleMidiMapOverlay();
    void openNotePickerForTrack (int trackIndex, juce::Component& anchor);
    void openMacroEditorForTrack (int trackIndex, juce::Component& anchor);
    void openSlotMapForTrack (int trackIndex, juce::Component& anchor);
    void positionActivePopover();
    void closeAllNotePickers();

    SliderRhythmMidiProcessor& processor;
    juce::SharedResourcePointer<SharedAppState> sharedState;
    // Per-instance LookAndFeel objects prevent cross-talk between sibling editors in the same host process.
    slidertheme::StudioLookAndFeel mainLnf;
    sliderui::ZoneFaderLookAndFeel faderLnf { &mainLnf };
    uiprefs::Settings uiPrefs;
    juce::Component::SafePointer<juce::AlertWindow> activeDialog;
    juce::TooltipWindow tooltipWindow { this, 450 };

    std::unique_ptr<RootCanvas> rootCanvas;
    juce::Component stripContent;
    juce::Viewport viewport;
    std::vector<std::unique_ptr<TrackStrip>> strips;
    std::unique_ptr<sliderui::MidiMapPanel> midiMapPanel;
    std::unique_ptr<FloatingPopoverFrame> activePopoverFrame;
    ActivePopoverKind activePopoverKind = ActivePopoverKind::none;
    int activePopoverTrack = -1;
    juce::Component::SafePointer<juce::Component> activePopoverAnchor;
    juce::Component::SafePointer<sliderui::NotePickerPopover> activeNotePickerPtr;
    juce::Component::SafePointer<sliderui::MacroEditorPopover> activeMacroEditorPtr;
    juce::Component::SafePointer<sliderui::SlotMapPopover> activeSlotMapPtr;
    std::optional<sliderseq::Pattern> patternClipboard;

    int shownTrackCount = 0;
    int focusedTrackIndex = 0;
    int exportBars = 4;
    bool exportFocusedTrackOnly = false;
    bool exportMatchLoopPhase = false;
    uint64_t lastSeenVersion = 0;
    uint64_t lastSeenPrefsGen = 0;
    uint64_t lastSeenDiskStamp = 0;
    int diskCheckDivider = 0;
    bool cachedAllThru = false;
    bool choosingLearnTarget = false;
    sliderui::NotePickerPopover::Mode notePickerMode = sliderui::NotePickerPopover::Mode::pads;
    bool notePickerAudition = true;
    juce::String transientNotice;
    int64_t transientNoticeUntilMs = 0;
};
