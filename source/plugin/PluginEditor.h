// MS2000R VST3 editor (phase 2, VST3-2): the vector front panel (gui/vector_panel.h - the same layout the
// standalone draws) on a JUCE Graphics backend, and a Settings page for what sits on the rear panel or inside.
#pragma once
#include <JuceHeader.h>
#include <string>
#include "PluginProcessor.h"
#include "core/lcd_gui.h"
#include "gui/vector_panel.h"
#include "core/knob_follow.h"

class Ms2kEditor : public juce::AudioProcessorEditor, private juce::Timer, private juce::ListBoxModel
{
public:
    explicit Ms2kEditor(Ms2kProcessor& p);
    ~Ms2kEditor() override;
    void paint(juce::Graphics& g) override;
    void resized() override;

    void mouseDown(const juce::MouseEvent& e) override;
    void mouseDrag(const juce::MouseEvent& e) override;
    void mouseUp(const juce::MouseEvent& e) override;
    void mouseMove(const juce::MouseEvent& e) override;
    void mouseExit(const juce::MouseEvent& e) override;
    void mouseDoubleClick(const juce::MouseEvent& e) override;
    void mouseWheelMove(const juce::MouseEvent& e, const juce::MouseWheelDetails& w) override;

    // the mouse as the panel sees it (read by the backends)
    struct Mouse {
        VPanel::V2 pos; bool inside = false, btn = false, press = false, dbl = false, shift = false;
        float dragY = 0.0f, wheel = 0.0f, lastY = 0.0f;
        std::string active;                 // the item the button went down on
    };

private:
    void timerCallback() override;
    void runInput();                        // the panel's input pass (no drawing)
    void showTab(int t);
    juce::Rectangle<float> panelArea() const;
    void drawLcd(juce::Graphics& g, juce::Rectangle<float> r);
    void setupIo();

    Ms2kProcessor& m_proc;
    VPanel::IO m_io;
    float m_lit[8][12] = {};
    bool m_shown[8][12] = {};
    Mouse m_mouse;
    LcdGuiSnapshot m_lcd{};
    uint8_t m_cg[256][8] = {}; bool m_cgOk = false;
    juce::Typeface::Ptr m_face;
    juce::Image m_static;                   // the printed panel (VPanel layer false), at the display's pixel scale
    // LCD-DOTS-1: the dot matrix at its device size, remade only when the dots or the size change
    juce::Image m_lcdImg;
    std::vector<uint8_t> m_lcdShown;        // per dot of the 95 x 17 grid: 0 no dot (between cells), 1 unlit, 2 lit
    bool m_dirty = true;
    int m_tab = 0;
    int m_demoPhase = 0; juce::uint32 m_demoT0 = 0;
    double m_paintMs = 0.0;
    // R2 diagnostics, default OFF: MS2K_EDITORSHOT=<file.png> writes this editor's own pixels (never the
    // screen) 3 s after it opens; MS2K_EDITORTEST=latch first Shift+clicks pads 1 and 5 and EXIT through
    // the same input pass the mouse uses.
    int m_testTick = -1;
    juce::String m_shotPath, m_testMode, m_testResult;
    void testClick(float px, float py, bool shift);
    void testMouse(float px, float py, bool down);   // a press held until the matching release (microKORG keyboard test)

    juce::TextButton m_tabPanel{ "Panel" }, m_tabSettings{ "Settings" };
    juce::ToggleButton m_mic2{ "AUDIO IN 2 = MIC  (rear panel switch SW1; off = LINE)" };
    juce::ToggleButton m_clock{ "Host tempo -> MIDI clock  (for GLOBAL: MIDI Clock = Ext; 24 clocks a quarter into MIDI IN)" };
    juce::ToggleButton m_dac20{ "DAC 20-bit  (the AK4522 hears the 20 MSBs; off = all 24 bits)" };
    juce::TextButton m_demo{ "Demo songs  (EXIT + GLOBAL)" };
    juce::TextButton m_syxLoad{ MS2K_PLUGIN_MICROKORG ? "Load .syx / .prg..." : "Load .syx..." }, m_syxSave{ "Save all programs as .syx..." };
    juce::Label m_syxStatus;
    juce::Slider m_boost;                              // OUT-BOOST-1
    juce::Label m_boostLbl;
    juce::ToggleButton m_powerSw{ "POWER switch on the Master VOLUME: off at the minimum, as on the unit (off: a fade to 0 keeps it running)" };
    juce::ToggleButton m_sysexOut{ "MIDI OUT SysEx -> host  (off for hosts that stop on a plugin's SysEx output, e.g. VSTHost)" };
    juce::ToggleButton m_transport{ "Host transport -> Start / Stop  (the arpeggiator starts on a quarter note with the host)" };
    // LIBRARY-1: the programs of a .syx file (PRG-1: microKORG, or a Sound Editor .prg); a click sends one to the edit buffer
    juce::TextButton m_tabLibrary{ "Library" }, m_libOpen{ MS2K_PLUGIN_MICROKORG ? "Open .syx / .prg..." : "Open .syx..." };
    juce::ListBox m_list{ "programs", nullptr };
    juce::Label m_libFile, m_libStatus;
    std::vector<MS2000::SyxTool::Program> m_programs;
    void loadLibrary(const juce::String& path);
    int getNumRows() override { return int(m_programs.size()); }
    void paintListBoxItem(int row, juce::Graphics& g, int w, int h, bool selected) override;
    void listBoxItemClicked(int row, const juce::MouseEvent&) override;
    // KNOB-FOLLOW: the pots drawn from the edit buffer (or where the physical pots stand)
    juce::ToggleButton m_dspThr{ "DSP on a second core  (less load on the host's audio thread, more CPU in total; from the next start)" };
    juce::ToggleButton m_follow{ "Knobs show the program  (off: a pot stays where you leave it, as on the unit)" };
    uint16_t m_disp[4][8] = {};
    int m_lastMoved = -1; juce::uint32 m_lastMoveMs = 0;
    bool m_userSet[4][8] = {};                           // KNOB-FOLLOW-2: pots the user moved since the program came up
    uint64_t m_progId = 0;                               // KNOB-FOLLOW-2: name + timbre of the program the pots follow
    bool refreshKnobs();                    // true when a drawn pot changed
    juce::TextButton m_homeBtn{ "Choose the " MS2K_PLUGIN_NAME " folder..." };
    std::unique_ptr<juce::FileChooser> m_chooser;
    juce::Label m_help, m_status;

    JUCE_DECLARE_NON_COPYABLE_WITH_LEAK_DETECTOR(Ms2kEditor)
};
