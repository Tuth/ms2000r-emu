// MS2000R VST3 (phase 1, 2026-09-28). The emulator driven by the host's audio callback through
// Ms2kRunner::render() (ENGINE-BLOCK): the DSP's 48 kHz frames resampled to the host rate, MIDI in at its
// frame offset, MIDI OUT (the firmware's TDR1 stream) regrouped into messages and handed back to the host.
//
// STATED for phase 1:
//  - one machine per copy of this binary (the emulator core keeps function-local statics and globals); MULTI-1
//    (2026-10-02): the bundle's loader module (shim/ms2k_vst3_shim.cpp) gives every further instance its own copy;
//  - the emulator opens its files by relative path, so the plugin makes the MS2000 folder the process's
//    working directory: MS2K_HOME, else Documents\MS2000R, else a folder above the plugin binary - the first holding flash.bin;
//  - audio input (vocoder / Audio In) is passed through only at a host rate of 48 kHz;
//  - no plugin state yet: the machine keeps its own (flash state / NVRAM files in that folder).
//
// Phase 2 (VST3-2, 2026-09-28), STATED:
//  - the project holds the machine: the flash sectors that are not factory any more (Global WRITE, program
//    WRITE - FlashROM::stateMask), the 32 knob positions, VR30/VR31, SW1, the DAC option, the volume and the
//    editor's size. A fresh instance (no project state) powers on with the MS2000 folder's flash state, as
//    the standalone does; the plugin never writes that folder's flash state files - its own lives in the project;
//  - a project state with a different flash, arriving while the machine runs, is a power cycle: the machine
//    is stopped and started again with that flash (processBlock plays silence meanwhile);
//  - Audio In at any host rate: the inputs are resampled host rate -> 48 kHz (Lagrange), as the output is.
#include "PluginProcessor.h"
#include "PluginEditor.h"
#include <cstdlib>
#include <filesystem>
#include "core/rom_paths.h"
#include <cmath>

namespace {
std::atomic<bool> g_machineTaken{ false };
std::atomic<int> g_liveProcessors{ 0 };   // MULTI-1: read by the loader module (ms2k_liveProcessors)
std::atomic<int> g_createdProcessors{ 0 };   // MAC-4: ever constructed here - the AU loader's "handed out and opened"
// microKORG (MS2K_MODEL=K): its own DRAM layout, found with MS2K_FINDBYTES (docs/microkorg_plan.md). The program
// bank (kProgramBankOffset), the 254-byte program and the global data in flash are where the MS2000 has them.
uint32_t editBufferAddr() { return MS2000::ms2kModelK() ? 0x4027B8u : 0x402E0Eu; }
constexpr uint32_t kProgramBankOffset = 0xA0400u;
constexpr size_t kProgramBytes = 254;
uint32_t globalBufferAddr() { return MS2000::ms2kModelK() ? 0x402BB0u : 0x403206u; }
constexpr uint32_t kGlobalFlashOffset = 0xA0010u;
constexpr size_t kGlobalBytes = 200;
constexpr size_t kGlobalSysExByte = 16;   // TABLE 6 GLOBAL PARAMETER: byte 16 bit 7 = SystemEx filter (0 Dis, 1 Ena)

bool isSafeScreenKey(unsigned col, unsigned row)
{
    const bool root = col == 3 && (row == 6 || row == 7);
    const bool lcdNavigation = col == 4 && (row == 0 || row == 2 || row == 3 || row == 6 || row == 7);
    const bool selection = (col == 0 && row == 3) || (col == 1 && row == 2);
    return root || lcdNavigation || selection;
}

bool validEditBuffer(const std::vector<uint8_t>& p)
{
    if (p.size() != kProgramBytes) return false;
    bool hasName = false;
    for (size_t i = 0; i < 12; ++i) {
        if (p[i] < 0x20 || p[i] >= 0x7F) return false;
        hasName = hasName || p[i] != 0x20;
    }
    return hasName || MS2000::ms2kModelK();   // the microKORG v1.03 factory programs have blank names
}

bool validGlobalData(const std::vector<uint8_t>& p)
{
    return p.size() == kGlobalBytes && std::any_of(p.begin(), p.end(), [](uint8_t b) { return b != 0; });
}

int findProgram(const std::vector<uint8_t>& p, const uint8_t* flash)
{
    if (!validEditBuffer(p) || flash == nullptr) return -1;
    for (int i = 0; i < 128; ++i) {
        const auto* q = flash + kProgramBankOffset + size_t(i) * kProgramBytes;
        if (std::equal(p.begin(), p.end(), q)) return i;
    }
    int found = -1;
    for (int i = 0; i < 128; ++i) {
        const auto* q = flash + kProgramBankOffset + size_t(i) * kProgramBytes;
        if (std::equal(p.begin(), p.begin() + 12, q)) {
            if (found >= 0) return -1;
            found = i;
        }
    }
    return found;
}

// MULTI-MODEL: a folder whose flash.bin is the other synth's image is not this plugin's (rom_paths.h detectModel)
bool otherModel(const juce::File& d)
{
    const juce::File f = d.getChildFile("flash.bin");
    return f.existsAsFile() && ms2k::detectModel(std::filesystem::path(f.getFullPathName().toWideCharPointer())) != (MS2K_PLUGIN_MICROKORG ? 'K' : 'R');
}
bool validHome(const juce::File& d)
{
    // BOOTROM-1: the public boot-362.bin is enough - the emulator corrects its two words in memory.
    // ROM-PATHS-1: beside flash.bin or in its "full FW" subfolder (rom_paths.h)
    return ms2k::hasRoms(std::filesystem::path(d.getFullPathName().toWideCharPointer())) && !otherModel(d);
}
juce::String missingRoms(const juce::File& d)
{
    if (otherModel(d)) return juce::String("its flash.bin is ") + (MS2K_PLUGIN_MICROKORG ? "an MS2000" : "a microKORG") + " image - this is the " MS2K_PLUGIN_NAME " plugin";
    return juce::String(ms2k::missingRoms(std::filesystem::path(d.getFullPathName().toWideCharPointer())));
}
// HOME-1 (2026-10-01): the folder picked in Settings, kept for every instance and project
juce::File homeSetting() { return juce::File::getSpecialLocation(juce::File::userApplicationDataDirectory).getChildFile(MS2K_PLUGIN_NAME).getChildFile("home.txt"); }

juce::File findHome()
{
    juce::StringArray cands;
    if (const char* e = std::getenv("MS2K_HOME"); e && *e) cands.add(e);
    if (homeSetting().existsAsFile()) cands.add(homeSetting().loadFileAsString().trim());
    cands.add(juce::File::getSpecialLocation(juce::File::userDocumentsDirectory).getChildFile(MS2K_PLUGIN_NAME).getFullPathName());
    // PUBLIC-1: the folders above the plugin binary (...\X\VST3\MS2000R.vst3\Contents\x86_64-win\MS2000R.vst3 -> X)
    // MULTI-1: an engine copy runs from %TEMP%; the loader module names the real plugin binary in MS2K_PLUGIN_BINARY_<name>
    // (MULTI-MODEL: per plugin - the variable is the process's, and an MS2000R and a microKORG loader may both be in it)
    const auto loader = juce::SystemStats::getEnvironmentVariable("MS2K_PLUGIN_BINARY_" MS2K_PLUGIN_NAME, {});
    const juce::File binary = loader.isNotEmpty() ? juce::File(loader) : juce::File::getSpecialLocation(juce::File::currentExecutableFile);
    for (auto d = binary.getParentDirectory(); d.exists() && cands.size() < 16; d = d.getParentDirectory()) {
        cands.add(d.getFullPathName());
        if (d.isRoot()) break;
    }
    for (auto& c : cands) {
        juce::File d(c);
        if (validHome(d)) return d;
    }
    return {};
}
} // namespace

Ms2kProcessor::Ms2kProcessor()
    : AudioProcessor(BusesProperties()
                         .withInput("Audio In", juce::AudioChannelSet::stereo(), false)
                         .withOutput("Output", juce::AudioChannelSet::stereo(), true))
{
    ++g_liveProcessors;
    ++g_createdProcessors;
    // MULTI-MODEL: this plugin is one model, set in its own copy of the core before anything reads it (the parameters
    // and the panel depend on it) - not through MS2K_MODEL, which the other plugin in the same host would share.
    // The MS2000R still honours a user's MS2K_MODEL (its diagnostics); the microKORG is always the microKORG.
    if (MS2K_PLUGIN_MICROKORG || !std::getenv("MS2K_MODEL")) MS2000::ms2kSetModel(MS2K_PLUGIN_MICROKORG ? 'K' : 'R');
    if (MS2000::ms2kModelK()) { m_paramDefs = ms2kparams::kParamsK; m_nParams = ms2kparams::kCountK; }
    for (auto& m : knobs) for (auto& v : m) v = 512;     // every pot at its centre, as the standalone's default
    if (MS2000::ms2kModelK()) knobs[0][1] = 0;           // microKORG: AN1 is the mod wheel, at rest at 0
    loadGlobalSettings();                                // SETTINGS-1
    // AUTOMATION-1: one host parameter per physical control (panel_params.h)
    for (auto& r : m_knobParam) for (auto& v : r) v = -1;
    for (auto& r : m_keyParam) for (auto& v : r) v = -1;
    for (int i = 0; i < m_nParams; ++i) {
        const auto& d = m_paramDefs[i];
        const juce::ParameterID pid{ d.id, 1 };
        juce::RangedAudioParameter* p = nullptr;
        if (d.kind == ms2kparams::kKey || d.kind == ms2kparams::kMic) p = new juce::AudioParameterBool(pid, d.name, false);
        else p = new juce::AudioParameterFloat(pid, d.name, juce::NormalisableRange<float>(0.0f, 1.0f), d.kind == ms2kparams::kKnob ? 512.0f / 1023.0f : 1.0f);
        addParameter(p);
        m_params[size_t(i)] = p;
        if (d.kind == ms2kparams::kKnob) m_knobParam[d.a][d.b] = i;
        if (d.kind == ms2kparams::kKey) m_keyParam[d.a][d.b] = i;
    }
    syncParams();
    m_syx.setSend([this](const uint8_t* p, size_t n) { if (m_runner) m_runner->sendMIDIData(p, n); });
    m_syx.setClock([this] { return double(m_frames.load(std::memory_order_relaxed)) / (m_hostRate > 0 ? m_hostRate : 48000.0); });   // machine time
    startTimerHz(10);
}

// SYX-1: the .syx tool runs on the message thread. R2 diagnostics (default OFF): MS2K_SYXIMPORT=<file> loads it
// once the machine has played 5 s, then MS2K_SYXEXPORT=<file> saves all programs; results on stdout.
// HOSTDIAG-1: diagnostics go to a FILE (%TEMP%\ms2k_hostdiag.log), never to OutputDebugString - that call
// blocks until a debugger output viewer takes the line, and a stalled DebugView froze the host's message
// thread inside our timer (measured: vsthost main thread in OutputDebugStringA -> WaitForSingleObject).
static void ms2kDiagLog(const juce::String& line)
{
    static const juce::File f = juce::File::getSpecialLocation(juce::File::tempDirectory).getChildFile("ms2k_hostdiag.log");
    f.appendText(juce::Time::getCurrentTime().toString(false, true, true, true) + " " + line + "\n", false, false, "\n");
}

void Ms2kProcessor::timerCallback()
{
    m_syx.poll();
    powerSwitchPoll();
    restoreProjectEditBuffer();
    restoreProjectAudioInThru();
    restoreProjectScreen();
    // HOSTDIAG-1 (R2, default off): MS2K_HOSTDIAG=1 -> once a second to the debugger output (DebugView): is the
    // host still calling processBlock, does the machine advance, and does render() hand out silence. For the
    // VSTHost-only freeze after Demo -> EXIT (2026-10-08): all threads idle-wait in the dump, no spinner.
    if (static const bool diag = [] { const char* e = std::getenv("MS2K_HOSTDIAG"); return e && *e && *e != '0'; }();
        diag && m_runner && ++m_hostDiagTick >= 10) {
        m_hostDiagTick = 0;
        auto& cpu = m_runner->getEmulator();   // read unsynchronised: a diagnostic, values may be a moment stale
        ms2kDiagLog(juce::String::formatted("[MS2K-HOSTDIAG] blocks=%llu frames=%llu silence=%llu h8pc=%06X h8cyc=%llu",
            (unsigned long long)m_blocks.load(), (unsigned long long)m_frames.load(),
            (unsigned long long)m_runner->renderSilenceFrames(), unsigned(cpu.getProgramCounter()),
            (unsigned long long)cpu.getCycles()));
        juce::String rt;
        for (int i = 0; i < 8; ++i) if (const auto c = m_diagRt[i].load()) rt << juce::String::toHexString(0xF8 + i).toUpperCase() << "x" << juce::String((juce::int64)c) << " ";
        if (rt.isNotEmpty()) ms2kDiagLog("[MS2K-MIDIOUT] realtime totals: " + rt);
        {   // FREEZE-PC hunt: the keys the panel holds down (a stuck key blocks the program pads) and the LCD
            juce::String held;
            for (unsigned c = 0; c < 8; ++c) for (unsigned r = 0; r < 8; ++r) if (m_swHeld[c][r]) held << int(c) << "," << int(r) << " ";
            const LcdGuiSnapshot s = m_runner->getLcdGuiSnapshot();
            ms2kDiagLog("[MS2K-PANEL] held=" + (held.isEmpty() ? juce::String("-") : held) + " lcd=\"" + juce::String(s.line0) + "|" + juce::String(s.line1) + "\"");
        }
        const uint32_t w = m_diagOutW.load(std::memory_order_acquire);
        if (w - m_diagOutR > 256) m_diagOutR = w - 256;
        for (int n = 0; m_diagOutR != w && n < 40; ++m_diagOutR, ++n) {
            const auto& m = m_diagOut[m_diagOutR & 255];
            juce::String h; for (int i = 0; i < m.len && i < 7; ++i) h << juce::String::toHexString(m.b[i]).paddedLeft('0', 2).toUpperCase() << " ";
            ms2kDiagLog("[MS2K-MIDIOUT] blk=" + juce::String((juce::int64)m.blk) + " len=" + juce::String(int(m.len)) + " " + h);
        }
    }
    static const char* imp = std::getenv("MS2K_SYXIMPORT");
    static const char* exp = std::getenv("MS2K_SYXEXPORT");
    static const char* prg = std::getenv("MS2K_SYXPROGRAM");   // LIBRARY-1 diag: "<file>|<index>" after 5 s
    if (prg && m_syxDiag == 0 && m_frames.load() > uint64_t(5.0 * m_hostRate)) {
        m_syxDiag = 1;
        const std::string a(prg); const auto bar = a.rfind('|');
        std::vector<MS2000::SyxTool::Program> pr; std::string err;
        if (bar != std::string::npos && MS2000::SyxTool::parsePrograms(a.substr(0, bar), pr, err)) {
            const size_t k = size_t(std::atoi(a.c_str() + bar + 1));
            std::printf("[SYX] library: %zu programs, sending #%zu '%s'\n", pr.size(), k, k < pr.size() ? pr[k].name.c_str() : "?");
            if (k < pr.size()) m_syx.startProgram(pr[k].data, pr[k].name);
        } else std::printf("[SYX] library: %s\n", err.c_str());
    }
    if (prg && m_syxDiag == 1 && !m_syx.busy()) { m_syxDiag = 3; std::printf("[SYX] %s\n", m_syx.status().c_str()); std::fflush(stdout); }
    if (!imp && !exp) return;
    static uint64_t f0 = 0;
    if (m_syxDiag == 0 && m_frames.load() > uint64_t(5.0 * m_hostRate)) { m_syxDiag = 1; f0 = m_frames.load(); if (imp) m_syx.startImport(imp); }
    else if (m_syxDiag == 1 && !m_syx.busy()) { m_syxDiag = 2; if (imp) std::printf("[SYX] %s (machine time %.1f s)\n", m_syx.status().c_str(), double(m_frames.load() - f0) / m_hostRate); if (exp) m_syx.startExport(exp); }
    else if (m_syxDiag == 2 && !m_syx.busy()) { m_syxDiag = 3; if (exp) std::printf("[SYX] %s\n", m_syx.status().c_str()); std::fflush(stdout); }
}

Ms2kProcessor::~Ms2kProcessor()
{
    stopTimer();
    stopMachine();
    if (m_owner) g_machineTaken = false;
    --g_liveProcessors;
}

// MULTI-1: how many machines this copy of the binary holds; the loader module (shim/ms2k_vst3_shim.cpp) gives a new
// instance a copy where this is 0
#ifdef _WIN32
extern "C" __declspec(dllexport) int ms2k_liveProcessors() { return g_liveProcessors.load(); }
#else
extern "C" __attribute__((visibility("default"))) int ms2k_liveProcessors() { return g_liveProcessors.load(); }
// MAC-4: the AU loader (shim/ms2k_au_shim.cpp) - an engine copy handed to a new instance is busy until this has grown
extern "C" __attribute__((visibility("default"))) int ms2k_createdProcessors() { return g_createdProcessors.load(); }
#endif

void Ms2kProcessor::stopMachine()
{
    if (m_runner) {
        if (m_home != juce::File()) m_home.setAsCurrentWorkingDirectory();   // MULTI-MODEL: its NVRAM into its own folder
        m_runner->getEmulator().setMidiOutSink(nullptr);
        m_runner->stop();
        m_runner.reset();
    }
}

void Ms2kProcessor::setKnob(unsigned mux, unsigned x, uint16_t v)
{
    if (mux >= 4 || x >= 8) return;
    knobs[mux][x] = v;
    if (m_runner) m_runner->getEmulator().setPanelKnob(mux, x, v);
}

void Ms2kProcessor::setSwitch(unsigned col, unsigned row, bool down)
{
    if (col < 8 && row < 8) m_swHeld[col][row] = down;
    if (m_runner) m_runner->getEmulator().setPanelSwitch(col, row, down);
}

void Ms2kProcessor::applyInputStage()
{
    if (auto* d = m_runner ? m_runner->getEmulator().dsp() : nullptr) d->setInputStage(in1, in2, mic2);
}

void Ms2kProcessor::applyDac()
{
    if (auto* d = m_runner ? m_runner->getEmulator().dsp() : nullptr) d->setDac20(dac20);
}

void Ms2kProcessor::applyPanel()
{
    if (!m_runner) return;
    for (unsigned m = 0; m < 4; ++m) for (unsigned x = 0; x < 8; ++x) m_runner->getEmulator().setPanelKnob(m, x, knobs[m][x]);
    applyInputStage(); applyDac(); applyVolume();
    for (unsigned c = 0; c < 8; ++c) for (unsigned r = 0; r < 8; ++r)
        if (m_swHeld[c][r]) m_runner->getEmulator().setPanelSwitch(c, r, true);
    if (MS2000::ms2kModelK()) for (unsigned i = 0; i < 3; ++i) m_runner->getEmulator().setRotaryK(3 + i, dial[i]);
}

void Ms2kProcessor::setDial(unsigned out, unsigned pos)
{
    if (out < 3 || out > 5) return;
    dial[out - 3] = uint8_t(pos);
    if (m_runner) m_runner->getEmulator().setRotaryK(out, pos);
}

void Ms2kProcessor::keyboardKey(unsigned key, bool down, float gapMs)
{
    if (m_runner) m_runner->getEmulator().kKey(key, down, gapMs);
}

void Ms2kProcessor::clearStreams()
{
    m_srcL.clear(); m_srcR.clear(); m_interpL.reset(); m_interpR.reset();
    m_outBytes.clear(); m_outStatus = 0; m_outHave = 0; m_outSysex = false; m_sysex.clear();
    for (int ch = 0; ch < 2; ++ch) { m_inFifo[ch].clear(); m_inInterp[ch].reset(); }
}

// ---- AUTOMATION-1 ----
float Ms2kProcessor::panelValue(int i) const
{
    const auto& d = m_paramDefs[i];
    switch (d.kind) {
    case ms2kparams::kKnob:   return float(knobs[d.a][d.b]) / 1023.0f;
    case ms2kparams::kKey:    return m_swHeld[d.a][d.b] ? 1.0f : 0.0f;
    case ms2kparams::kVolume: return volume;
    case ms2kparams::kIn1:    return in1;
    case ms2kparams::kIn2:    return in2;
    case ms2kparams::kMic:    return mic2 ? 1.0f : 0.0f;
    }
    return 0.0f;
}

void Ms2kProcessor::syncParams()
{
    for (int i = 0; i < m_nParams; ++i) {
        const float v = panelValue(i);
        m_applied[size_t(i)].store(v);
        if (std::abs(m_params[size_t(i)]->getValue() - v) > 1.0e-6f) m_params[size_t(i)]->setValueNotifyingHost(v);
    }
}

// Audio thread. live = the machine lock is held and a machine runs; otherwise the control is only stored (the next
// power-on / reboot sets it into the machine with applyPanel).
void Ms2kProcessor::pollParams(bool live)
{
    bool stage = false;
    for (int i = 0; i < m_nParams; ++i) {
        const float v = m_params[size_t(i)]->getValue();
        if (std::abs(v - m_applied[size_t(i)].load(std::memory_order_relaxed)) <= 1.0e-6f) continue;
        m_applied[size_t(i)].store(v, std::memory_order_relaxed);
        const auto& d = m_paramDefs[i];
        switch (d.kind) {
        case ms2kparams::kKnob: {
            const uint16_t q = uint16_t(juce::jlimit(0, 1023, int(v * 1023.0f + 0.5f)));
            if (live) setKnob(d.a, d.b, q); else knobs[d.a][d.b] = q;
            break; }
        case ms2kparams::kKey:
            if (live) setSwitch(d.a, d.b, v >= 0.5f); else m_swHeld[d.a][d.b] = v >= 0.5f;
            break;
        case ms2kparams::kVolume: volume = v; applyVolume(); break;
        case ms2kparams::kIn1: in1 = v; stage = true; break;
        case ms2kparams::kIn2: in2 = v; stage = true; break;
        case ms2kparams::kMic: mic2 = v >= 0.5f; stage = true; break;
        }
    }
    if (stage && live) applyInputStage();
}

void Ms2kProcessor::userParam(int i, float v)
{
    if (i < 0) return;
    auto* p = m_params[size_t(i)];
    if (!m_gesture[size_t(i)]) { p->beginChangeGesture(); m_gesture[size_t(i)] = true; m_anyGesture = true; }
    m_applied[size_t(i)].store(v);
    p->setValueNotifyingHost(v);
}

void Ms2kProcessor::userKnob(unsigned mux, unsigned x, uint16_t v)
{
    setKnob(mux, x, v);
    if (mux < 4 && x < 8) userParam(m_knobParam[mux][x], float(v) / 1023.0f);
}

void Ms2kProcessor::userKey(unsigned col, unsigned row, bool down)
{
    if (down && m_runner && col == 4 && (row == 4 || row == 5)) {
        const auto lcd = m_runner->getLcdGuiSnapshot();
        if (juce::String(lcd.line1).startsWith("AudioInThru:")) {
            std::lock_guard<std::mutex> l(m_globalDataMx);
            m_projectAudioInThru = row == 4;
        }
    }
    if (down && !MS2000::ms2kModelK()) rememberScreenKey(col, row);   // LCD pages: the MS2000 only
    setSwitch(col, row, down);
    if (col < 8 && row < 8) userParam(m_keyParam[col][row], down ? 1.0f : 0.0f);
}

void Ms2kProcessor::rememberScreenKey(unsigned col, unsigned row)
{
    std::lock_guard<std::mutex> l(m_screenMx);
    if (m_restoreScreenDown && m_runner && m_restoreScreenIndex + 1 < m_screenKeys.size())
        m_runner->getEmulator().setPanelSwitch(m_screenKeys[m_restoreScreenIndex], m_screenKeys[m_restoreScreenIndex + 1], false);
    m_restoreScreenPending = false;
    m_restoreScreenDown = false;
    if ((col == 5 || col == 6) && row < 8) {
        m_screenKeys.clear();
        return;
    }

    const bool root = (col == 3 && (row == 6 || row == 7));
    if (!isSafeScreenKey(col, row)) return;
    if (root) m_screenKeys.clear();
    if (m_screenKeys.size() >= 128) return;
    m_screenKeys.push_back(uint8_t(col));
    m_screenKeys.push_back(uint8_t(row));
}

void Ms2kProcessor::userVolume()
{
    applyVolume();
    for (int i = 0; i < m_nParams; ++i)
        if (m_paramDefs[i].kind == ms2kparams::kVolume) userParam(i, volume);
}

void Ms2kProcessor::userInputs()
{
    applyInputStage();
    for (int i = 0; i < m_nParams; ++i) {
        const auto k = m_paramDefs[i].kind;
        if (k == ms2kparams::kIn1 || k == ms2kparams::kIn2 || k == ms2kparams::kMic) {
            const float v = panelValue(i);
            if (std::abs(m_params[size_t(i)]->getValue() - v) > 1.0e-6f) userParam(i, v);
        }
    }
}

void Ms2kProcessor::endUserEdits()
{
    if (!m_anyGesture) return;
    for (int i = 0; i < m_nParams; ++i)
        if (m_gesture[size_t(i)]) { m_params[size_t(i)]->endChangeGesture(); m_gesture[size_t(i)] = false; }
    m_anyGesture = false;
}

// PWR-SW-1: the Master VR's switch. Off: the flash is kept (the project's state from now on, the chip image in a
// DEV-FLASH build), the machine stops - dark LCD, silence. On: a cold boot from that flash, held keys down.
void Ms2kProcessor::powerSwitchPoll()
{
    if (!m_owner) return;
    const bool open = powerSwitchOpen();
    if (open && m_runner && !m_poweredOff) {
        std::lock_guard<std::mutex> l(m_machineMx);
        const auto& f = m_runner->getEmulator().getFlashROM();
        m_projectMask = f.stateMask();
        m_projectImage.assign(f.data(), f.data() + f.size());
        m_haveProjectFlash = true;
        std::vector<uint8_t> edit(kProgramBytes);
        for (size_t i = 0; i < edit.size(); ++i)
            edit[i] = m_runner->getEmulator().peekExternal(editBufferAddr() + uint32_t(i));
        if (validEditBuffer(edit)) {
            std::lock_guard<std::mutex> e(m_editBufferMx);
            m_projectProgram = findProgram(edit, f.data());
            m_projectEditBuffer = std::move(edit);
        }
        std::vector<uint8_t> global(kGlobalBytes);
        for (size_t i = 0; i < global.size(); ++i)
            global[i] = m_runner->getEmulator().peekExternal(globalBufferAddr() + uint32_t(i));
        {
            std::lock_guard<std::mutex> g(m_globalDataMx);
            if (m_sysexForced) global[kGlobalSysExByte] &= 0x7Fu;   // STATE-RECALL-2
            m_projectGlobalData = std::move(global);
        }
        stopMachine();
        clearStreams();
        m_poweredOff = true;
        setStatus("POWER off (Master VOLUME at its minimum)");
    } else if (!open && m_poweredOff) {
        std::lock_guard<std::mutex> l(m_machineMx);
        m_poweredOff = false;
        clearStreams();
        startMachine();
    }
}

bool Ms2kProcessor::isBusesLayoutSupported(const BusesLayout& layouts) const
{
    if (layouts.getMainOutputChannelSet() != juce::AudioChannelSet::stereo()) return false;
    const auto in = layouts.getMainInputChannelSet();
    return in.isDisabled() || in == juce::AudioChannelSet::stereo() || in == juce::AudioChannelSet::mono();
}

bool Ms2kProcessor::bootMachine()
{
    m_bootTried = true;
    if (g_machineTaken.exchange(true)) { setStatus("Only one " MS2K_PLUGIN_NAME " can run in a process."); return false; }
    m_owner = true;
    m_home = findHome();
    if (m_home == juce::File()) {
        setStatus("The " MS2K_PLUGIN_NAME " folder (flash.bin + boot-362.bin, the latter beside it or in its 'full FW' subfolder) was not found - Settings: Choose the folder.");
        return false;
    }
    m_home.setAsCurrentWorkingDirectory();
    if (!std::getenv("MS2K_MODEL")) _putenv_s("MS2K_MODEL", "R");
    if (powerSwitchOpen()) { m_poweredOff = true; setStatus("POWER off (Master VOLUME at its minimum)"); return true; }
    return startMachine();
}

// HOME-1: the folder chosen in Settings - saved for every instance; powers the machine on if it is not running yet
bool Ms2kProcessor::chooseHome(const juce::File& d)
{
    if (!validHome(d)) { setStatus("Missing in " + d.getFullPathName() + ": " + missingRoms(d)); return false; }
    homeSetting().getParentDirectory().createDirectory();
    homeSetting().replaceWithText(d.getFullPathName());
    if (m_runner) { setStatus("Saved: " + d.getFullPathName() + " - used from the next start"); return true; }
    if (!m_bootTried) { setStatus("Saved: " + d.getFullPathName()); return true; }   // prepareToPlay boots from it
    if (!m_owner) {
        if (g_machineTaken.exchange(true)) { setStatus("Only one " MS2K_PLUGIN_NAME " can run in a process."); return false; }
        m_owner = true;
    }
    std::lock_guard<std::mutex> l(m_machineMx);
    m_home = d;
    m_home.setAsCurrentWorkingDirectory();
    if (!std::getenv("MS2K_MODEL")) _putenv_s("MS2K_MODEL", "R");
    return startMachine();
}

bool Ms2kProcessor::startMachine()
{
    // MULTI-MODEL: the emulator opens its ROMs by relative path and the working directory is the whole process's -
    // another plugin of this source in the same host may have moved it since bootMachine()
    if (m_home != juce::File()) m_home.setAsCurrentWorkingDirectory();
    m_machineStartFrame.store(m_frames.load(std::memory_order_relaxed), std::memory_order_relaxed);
    MS2000::Ms2kConfig cfg;
    cfg.romPath = "flash.bin";
    cfg.cpuCyclesPerTick = 20000;
    cfg.sampleRate = 48000;
    cfg.quietBoot = true;
    cfg.useMmcss = false;
    cfg.audio.enabled = false;
    cfg.dspThread = dspThread.load();                       // DSP-THREAD: optional (Settings) - more total CPU, less on the host's audio thread
    cfg.flashStateSave = false;                              // the plugin's flash state lives in the project
    cfg.flashStateLoad = !m_haveProjectFlash;                // a fresh instance: the folder's, as the standalone
    if (m_haveProjectFlash && m_projectMask) { cfg.flashStateMask = m_projectMask; cfg.flashStateImage = m_projectImage; }
#if MS2K_DEV_FLASH
    cfg.devFlashPath = "MBM29LV800BA.bin";   // DEV-FLASH-1: developer build - the whole chip in the MS2000 folder
    cfg.flashStateLoad = false; cfg.flashStateMask = 0; cfg.flashStateImage.clear();
#endif
    MS2000::Ms2kGuiHooks hooks;
    hooks.logFn = [](const char*) {};
    m_runner = std::make_unique<MS2000::Ms2kRunner>(cfg, hooks);
    if (!m_runner->init()) {
        setStatus("The machine did not start (ROM load / init failed).");
        m_runner.reset();
        return false;
    }
    {
        std::lock_guard<std::mutex> l(m_globalDataMx);
        if (m_projectGlobalData.size() == kGlobalBytes) {
            auto& flash = m_runner->getEmulator().getFlashROM();
            if (flash.size() >= kGlobalFlashOffset + kGlobalBytes) {
                std::copy(m_projectGlobalData.begin(), m_projectGlobalData.end(), flash.data() + kGlobalFlashOffset);
                // STATE-RECALL-2: the edit buffer goes back as a PROGRAM DATA DUMP, and the firmware takes Korg
                // exclusive data only with GLOBAL SystemEx = Ena (MS2000 MIDI implementation; factory setting Dis -
                // measured: Dis gives "No answer to the Device Inquiry" and the project's sound was lost).
                bool recall = false;
                { std::lock_guard<std::mutex> e(m_editBufferMx); recall = validEditBuffer(m_projectEditBuffer); }
                m_sysexForced = recall && !(m_projectGlobalData[kGlobalSysExByte] & 0x80u);
                if (m_sysexForced) flash.data()[kGlobalFlashOffset + kGlobalSysExByte] |= 0x80u;
            }
        }
    }
    if (!m_runner->startManual()) {
        setStatus("The machine did not start (ROM load / init failed).");
        m_runner.reset();
        return false;
    }
    m_runner->getEmulator().setMidiOutSink([this](uint8_t b) {
        auto* d = m_runner ? m_runner->getEmulator().dsp() : nullptr;
        m_outBytes.push_back({ d ? d->txFrames() : 0, b });   // called on the audio thread, inside render()
        m_syx.feed(b);
    });
    applyPanel();
    {
        std::lock_guard<std::mutex> l(m_editBufferMx);
        if (validEditBuffer(m_projectEditBuffer)) { m_restoreEditPending = true; m_restoreEditTries = 0; m_restoreEditNotBefore = 0; }
    }
    {
        std::lock_guard<std::mutex> l(m_globalDataMx);
        m_restoreAudioInThruIndex = 0;
        m_restoreAudioInThruDown = false;
        m_restoreAudioInThruDelay = 2;
        m_restoreAudioInThruPending = m_projectAudioInThru;
    }
    {
        std::lock_guard<std::mutex> l(m_screenMx);
        m_restoreScreenIndex = 0;
        m_restoreScreenDown = false;
        m_restoreScreenDelay = 2;
        m_restoreScreenPending = !m_screenKeys.empty();
    }
    const uint32_t fm = m_runner->getEmulator().getFlashROM().stateMask();
    setStatus("running - " + m_home.getFullPathName() + (m_haveProjectFlash ? "  (flash from the project" : "  (flash from the folder")
              + (fm ? ", sectors " + juce::String::toHexString(int(fm)).toUpperCase() + ")" : ", factory)"));
    return true;
}

// STATE-RECALL-2: after the recall's dump the live GLOBAL data gets the project's own SystemEx = Dis back.
void Ms2kProcessor::releaseForcedSysEx()
{
    std::lock_guard<std::mutex> g(m_globalDataMx);
    if (!m_sysexForced) return;
    m_sysexForced = false;
    if (m_runner) {
        auto& cpu = m_runner->getEmulator();
        cpu.pokeExternal(globalBufferAddr() + uint32_t(kGlobalSysExByte), uint8_t(cpu.peekExternal(globalBufferAddr() + uint32_t(kGlobalSysExByte)) & 0x7Fu));
    }
}

void Ms2kProcessor::restoreProjectEditBuffer()
{
    std::vector<uint8_t> edit;
    int program = -1;
    bool release = false;
    {
        std::lock_guard<std::mutex> l(m_editBufferMx);
        if (m_restoreEditActive && !m_syx.busy()) { if (std::getenv("MS2K_STATEDIAG")) { std::printf("[STATE] edit buffer restore ended: %s\n", m_syx.status().c_str()); std::fflush(stdout); }   // R2 diagnostic, default off
            m_restoreEditActive = false;
            // STATE-RECALL-2: the first attempt goes out 3 s after the machine started, and the machine answers
            // MIDI only from about 4 s (boot). An unanswered attempt used to drop the project's sound for good
            // ("No answer to the Device Inquiry"). Now it stays pending and is sent again a second later, at most
            // 15 times; an answer of the machine (loaded, or a load/format error) ends it as before.
            const bool unanswered = m_syx.status().rfind("No answer", 0) == 0;
            if (unanswered && ++m_restoreEditTries < 15)
                m_restoreEditNotBefore = m_frames.load(std::memory_order_relaxed) + uint64_t(m_hostRate);
            else
                m_restoreEditPending = false;
            if (!m_restoreEditPending) release = true;
        }
        if (!release) {
        if (!m_restoreEditPending || m_restoreEditActive || m_syx.busy()) return;
        if (m_frames.load(std::memory_order_relaxed) < m_restoreEditNotBefore) return;
        edit = m_projectEditBuffer;
        program = m_projectProgram;
        }
    }
    if (release) { releaseForcedSysEx(); return; }
    if (!m_runner || !validEditBuffer(edit)) return;
    const auto now = m_frames.load(std::memory_order_relaxed);
    const auto started = m_machineStartFrame.load(std::memory_order_relaxed);
    if (now < started || double(now - started) < 3.0 * m_hostRate) return;

    std::vector<uint8_t> live(kProgramBytes);
    for (size_t i = 0; i < live.size(); ++i)
        live[i] = m_runner->getEmulator().peekExternal(editBufferAddr() + uint32_t(i));
    if (!validEditBuffer(live)) return;

    std::string name;
    for (size_t i = 0; i < 12 && edit[i] != 0; ++i) name.push_back(char(edit[i]));
    while (!name.empty() && name.back() == ' ') name.pop_back();
    if (m_syx.startProgram(edit, "project program " + name, program)) {
        std::lock_guard<std::mutex> l(m_editBufferMx);
        m_restoreEditActive = true;
    }
}

void Ms2kProcessor::restoreProjectAudioInThru()
{
    static constexpr unsigned keys[][2] = {
        { 3, 6 }, { 4, 6 }, { 4, 6 }, { 4, 6 }, { 4, 6 }, { 4, 4 }, { 4, 0 }
    };
    std::lock_guard<std::mutex> l(m_globalDataMx);
    if (!m_restoreAudioInThruPending || !m_runner) return;
    {
        std::lock_guard<std::mutex> e(m_editBufferMx);
        if (m_restoreEditPending || m_restoreEditActive) return;
    }
    if (m_syx.busy()) return;
    if (m_restoreAudioInThruDelay > 0) {
        --m_restoreAudioInThruDelay;
        return;
    }
    if (m_restoreAudioInThruIndex >= std::size(keys)) {
        m_restoreAudioInThruPending = false;
        m_restoreAudioInThruDown = false;
        return;
    }

    const auto& key = keys[m_restoreAudioInThruIndex];
    m_runner->getEmulator().setPanelSwitch(key[0], key[1], !m_restoreAudioInThruDown);
    if (m_restoreAudioInThruDown) {
        m_restoreAudioInThruDown = false;
        ++m_restoreAudioInThruIndex;
    } else {
        m_restoreAudioInThruDown = true;
    }
    m_restoreAudioInThruDelay = 1;
}

void Ms2kProcessor::restoreProjectScreen()
{
    std::lock_guard<std::mutex> l(m_screenMx);
    if (!m_restoreScreenPending || !m_runner) return;
    {
        std::lock_guard<std::mutex> g(m_globalDataMx);
        if (m_restoreAudioInThruPending) return;
    }
    {
        std::lock_guard<std::mutex> e(m_editBufferMx);
        if (m_restoreEditPending || m_restoreEditActive) return;
    }
    if (m_syx.busy()) return;
    if (m_restoreScreenDelay > 0) {
        --m_restoreScreenDelay;
        return;
    }
    if (m_restoreScreenIndex + 1 >= m_screenKeys.size()) {
        m_restoreScreenPending = false;
        m_restoreScreenDown = false;
        return;
    }

    const unsigned col = m_screenKeys[m_restoreScreenIndex];
    const unsigned row = m_screenKeys[m_restoreScreenIndex + 1];
    m_runner->getEmulator().setPanelSwitch(col, row, !m_restoreScreenDown);
    if (m_restoreScreenDown) {
        m_restoreScreenDown = false;
        m_restoreScreenIndex += 2;
    } else {
        m_restoreScreenDown = true;
    }
    m_restoreScreenDelay = 1;
}

void Ms2kProcessor::prepareToPlay(double sampleRate, int samplesPerBlock)
{
    m_hostRate = sampleRate > 0 ? sampleRate : 48000.0;
    const size_t cap = size_t(std::ceil(double(samplesPerBlock) * 48000.0 / m_hostRate)) + 64;
    m_srcL.reserve(cap * 2); m_srcR.reserve(cap * 2);
    m_tmpL.resize(cap); m_tmpR.resize(cap); m_tmpFlags.resize(cap);
    m_midiIn.reserve(256); m_outBytes.reserve(1024);
    m_interpL.reset(); m_interpR.reset();
    m_srcL.clear(); m_srcR.clear();
    for (int ch = 0; ch < 2; ++ch) { m_inInterp[ch].reset(); m_inFifo[ch].clear(); m_inFifo[ch].reserve(size_t(samplesPerBlock) * 2 + 64); }
    m_inTmp.resize(cap);
    if (!m_bootTried) bootMachine();
}

void Ms2kProcessor::processBlock(juce::AudioBuffer<float>& buffer, juce::MidiBuffer& midi)
{
    juce::ScopedNoDenormals noDenormals;
    m_blocks.fetch_add(1, std::memory_order_relaxed);   // HOSTDIAG-1
    const int N = buffer.getNumSamples();
    std::unique_lock<std::mutex> machine(m_machineMx, std::try_to_lock);   // a reboot holds it: silence
    pollParams(machine.owns_lock() && m_runner);                            // AUTOMATION-1: host automation -> panel
    if (!machine.owns_lock() || !m_runner || N <= 0) {
        {   // 2026-10-14 MIDI-DROP instrument (capped): with the SMF loaded every block died here -
            // which gate was it? (the [MIDI-COLL] prints never appeared at all in that run)
            static unsigned n = 0;
            if (n < 12) { ++n;
                std::fprintf(stderr, "[PB-DROP] lock=%d runner=%d N=%d t=%.2f s\n",
                             machine.owns_lock() ? 1 : 0, m_runner ? 1 : 0, N,
                             double(m_frames.load(std::memory_order_relaxed)) / m_hostRate);
            }
        }
        buffer.clear(); midi.clear(); return;
    }
    auto* dsp = m_runner->getEmulator().dsp();

    // DEMO-FMT-1 diag (off unless set): MS2K_DEMOAT=<s> presses the demo keys at that machine time, as the Settings
    // button does (EXIT, GLOBAL 200 ms later, both up after 1.4 s) - in machine time, so a run is repeatable
    if (static const char* demoAt = std::getenv("MS2K_DEMOAT"); demoAt && m_demoDiag < 3) {
        const double t = double(m_frames.load(std::memory_order_relaxed)) / m_hostRate, t0 = std::atof(demoAt);
        if (m_demoDiag == 0 && t >= t0) { setSwitch(4, 0, true); m_demoDiag = 1; }
        else if (m_demoDiag == 1 && t >= t0 + 0.2) { setSwitch(3, 6, true); m_demoDiag = 2; }
        else if (m_demoDiag == 2 && t >= t0 + 1.4) { setSwitch(3, 6, false); setSwitch(4, 0, false); m_demoDiag = 3; }
    }
    // BUG3 diag (off unless set): MS2K_DEMOYES=<s>:<n> presses +/YES (SS4 T4) n times from machine time s, 0.3 s
    // down / 0.3 s up - the demo song selector of the owner's manual, so a run can start at a given demo song
    if (static const char* demoYes = std::getenv("MS2K_DEMOYES"); demoYes) {
        static const double y0 = std::atof(demoYes);
        static const int yn = std::strchr(demoYes, ':') ? std::atoi(std::strchr(demoYes, ':') + 1) : 0;
        static int yState = 0;   // 2k = up before press k, 2k+1 = down
        const double t = double(m_frames.load(std::memory_order_relaxed)) / m_hostRate;
        if (yState < 2 * yn && t >= y0 + 0.3 * yState) { setSwitch(4, 4, (yState & 1) == 0); ++yState; }
    }

    // BANKSTORM diag (off unless set; H-bank vocoder hunt 2026-10-12): MS2K_BANKSTORM=<start s>,<period ms>,<hold ms>,<seed>[,<mode>]
    // At <start> s presses BANK/OCTAVE DOWN (switch 2,7) for 0.3 s to select bank H, then every <period> ms presses
    // a program pad: mode 0 = pseudo-random 1-16, mode 1 = the H08..H16 ping-pong walk (up then down, as on the panel).
    // Logs per press the LCD lines to %TEMP%\ms2k_bankstorm.log - the H12/H13 program-change death shows there.
    if (static const char* bs = std::getenv("MS2K_BANKSTORM"); bs) {
        static double b0 = 3.0, bper = 150.0, bhold = 50.0; static unsigned bseed = 1; static int bmode = 0;
        static const bool bparsed = std::sscanf(bs, "%lf,%lf,%lf,%u,%d", &b0, &bper, &bhold, &bseed, &bmode) > 0;
        (void)bparsed;
        const double t = double(m_frames.load(std::memory_order_relaxed)) / m_hostRate;
        auto padSw = [this](int k, bool d) { setSwitch(k < 8 ? 6u : 5u, 7u - unsigned(k % 8), d); };
        if (bmode == 4) {
            // control: no bank switch at all - straight into the pad walk, pads in bank A
            if (m_bankStormPhase == 0 && t >= b0) { m_bankStormPhase = 2; m_bankStormN = -1; }
        }
        // phase 0: press BANK DOWN at b0, release at b0+0.3 -> bank H
        if (m_bankStormPhase == 0 && t >= b0) { setSwitch(2u, 7u, true); m_bankStormPhase = 1; }
        else if (m_bankStormPhase == 1 && t >= b0 + 0.3) { setSwitch(2u, 7u, false); m_bankStormPhase = 2; m_bankStormN = -1; }
        // phase 2: the program-pad storm in bank H
        else if (m_bankStormPhase == 2 && t >= b0 + 1.0) {
            const long n = long((t - b0 - 1.0) * 1000.0 / bper);
            const double ph = (t - b0 - 1.0) * 1000.0 - double(n) * bper;
            if (n != m_bankStormN) {
                if (m_bankStormDown) padSw(m_bankStormPad, false);
                int k;
                if (bmode == 1 || bmode == 3 || bmode == 4) {
                    // walk 08..16 (indices 7..15) up then down: 7,8,...,15,14,...,8,7,...
                    const long tri = n % 16;
                    k = tri < 9 ? 7 + int(tri) : 7 + int(16 - tri);
                    // mode 3 control: BANK UP once in the middle (n=150) - do pads come back to life in bank A?
                    if (bmode == 3) {
                        if (n == 150 && m_bankStormBankUp == 0) { setSwitch(2u, 6u, true); m_bankStormBankUp = 1; }
                        else if (n == 151 && m_bankStormBankUp == 1) { setSwitch(2u, 6u, false); m_bankStormBankUp = 2; }
                    }
                } else if (bmode == 2) {
                    // the vocoder suspects only: ping-pong over H08..H14 (indices 7..13)
                    const long tri = n % 12;
                    k = tri < 7 ? 7 + int(tri) : 7 + int(12 - tri);
                } else if (bmode == 5) {
                    // VOC-DEATH-2: an explicit pad list, one press per period - MS2K_BANKSEQ="13,9,8" (pads 1-16,
                    // 0 = no press in that period); after the list, no more presses
                    static const std::vector<int> seq = [] { std::vector<int> v; const char* e = std::getenv("MS2K_BANKSEQ");
                        for (const char* p = e; p && *p; ) { v.push_back(std::atoi(p)); p = std::strchr(p, ','); if (p) ++p; } return v; }();
                    k = n >= 0 && size_t(n) < seq.size() ? seq[size_t(n)] - 1 : -1;
                } else {
                    bseed = bseed * 1103515245u + 12345u;
                    k = int((bseed >> 16) % 16u);
                }
                if (k < 0) { m_bankStormN = n; m_bankStormDown = false; } else {   // mode 5: no press this period
                const LcdGuiSnapshot s = m_runner->getLcdGuiSnapshot();
                char l0[17], l1[17];
                for (int i = 0; i < 16; ++i) { l0[i] = s.line0[i] >= 32 ? s.line0[i] : ' '; l1[i] = s.line1[i] >= 32 ? s.line1[i] : ' '; }
                l0[16] = l1[16] = 0;
                static const std::string blogPath = std::string(std::getenv("TEMP") ? std::getenv("TEMP") : ".") + "\\ms2k_bankstorm.log";
                if (FILE* f = std::fopen(blogPath.c_str(), "a")) {
                    std::fprintf(f, "%9.3f pad %2d | %s | %s\n", t, k + 1, l0, l1);
                    std::fclose(f);
                }
                m_bankStormPad = k; m_bankStormN = n;
                padSw(k, true);
                m_bankStormDown = true;
                }
            } else if (m_bankStormDown && ph >= bhold) {
                padSw(m_bankStormPad, false); m_bankStormDown = false;
            }
        }
    }

    // PADSTORM diag (off unless set; FREEZE-PC hunt 2026-10-08): MS2K_PADSTORM=<start s>,<period ms>,<hold ms>,<seed>
    // presses a pseudo-random program pad 1-16 every period (machine time) and logs, per press, the LCD, the H8 PC
    // and the wall time the last period took, to %TEMP%\ms2k_padstorm.log - a stuck program change shows there.
    if (static const char* ps = std::getenv("MS2K_PADSTORM"); ps) {
        static double s0 = 3.0, per = 150.0, hold = 50.0; static unsigned seed = 1;
        static const bool parsed = std::sscanf(ps, "%lf,%lf,%lf,%u", &s0, &per, &hold, &seed) > 0;
        (void)parsed;
        const double t = double(m_frames.load(std::memory_order_relaxed)) / m_hostRate;
        if (t >= s0) {
            const long n = long((t - s0) * 1000.0 / per);
            const double ph = (t - s0) * 1000.0 - double(n) * per;
            auto padSw = [this](int k, bool d) { setSwitch(k < 8 ? 6u : 5u, 7u - unsigned(k % 8), d); };
            if (n != m_stormN) {
                if (m_stormDown) padSw(m_stormPad, false);
                seed = seed * 1103515245u + 12345u;
                const int k = int((seed >> 16) % 16u);
                const LcdGuiSnapshot s = m_runner->getLcdGuiSnapshot();
                char l0[17], l1[17];
                for (int i = 0; i < 16; ++i) { l0[i] = s.line0[i] >= 0x20 ? s.line0[i] : '.'; l1[i] = s.line1[i] >= 0x20 ? s.line1[i] : '.'; }
                l0[16] = l1[16] = 0;
                const double now = juce::Time::getMillisecondCounterHiRes();
                static const std::string logPath = juce::File::getSpecialLocation(juce::File::tempDirectory).getChildFile("ms2k_padstorm.log").getFullPathName().toStdString();
                if (FILE* f = std::fopen(logPath.c_str(), "a")) {
                    std::fprintf(f, "%9.3f pad %2d | %s | %s | pc %06X | wall %7.1f ms\n", t, k + 1, l0, l1,
                                 unsigned(m_runner->getEmulator().getProgramCounter()), m_stormWall > 0 ? now - m_stormWall : 0.0);
                    std::fclose(f);
                }
                m_stormWall = now;
                padSw(k, true);
                m_stormPad = k; m_stormN = n; m_stormDown = true;
            } else if (m_stormDown && ph >= hold) {
                padSw(m_stormPad, false); m_stormDown = false;
            }
        }
    }

    // DEMO-FMT-1 diag (off unless set): MS2K_RAMDUMPAT=<s>[,<s>...]|<prefix> writes the DRAM (0x400000-0x47FFFF)
    // to <prefix>_<n>.bin at those machine times
    if (static const char* rd = std::getenv("MS2K_RAMDUMPAT"); rd) {
        const std::string a(rd); const auto bar = a.find('|');
        std::vector<double> at; for (size_t p = 0; p < bar;) { at.push_back(std::atof(a.c_str() + p)); p = a.find(',', p); if (p == std::string::npos || p > bar) break; ++p; }
        const double t = double(m_frames.load(std::memory_order_relaxed)) / m_hostRate;
        if (bar != std::string::npos && m_ramDumps < int(at.size()) && t >= at[size_t(m_ramDumps)]) {
            std::vector<uint8_t> ram(0x80000);
            for (uint32_t i = 0; i < 0x80000u; ++i) ram[i] = m_runner->getEmulator().peekExternal(0x400000u + i);
            if (FILE* f = std::fopen((a.substr(bar + 1) + "_" + std::to_string(m_ramDumps) + ".bin").c_str(), "wb")) { std::fwrite(ram.data(), 1, ram.size(), f); std::fclose(f); }
            ++m_ramDumps;
        }
    }

    // Audio In: input 1 = left, input 2 = right; at another host rate resampled to 48 kHz first (VST3-2).
    const int nIn = getTotalNumInputChannels();
    if (dsp && nIn > 0) {
        if (std::abs(m_hostRate - 48000.0) < 0.5) {
            dsp->pushAudioIn(0, buffer.getReadPointer(0), uint32_t(N));
            dsp->pushAudioIn(1, buffer.getReadPointer(nIn > 1 ? 1 : 0), uint32_t(N));
        } else {
            const double speed = m_hostRate / 48000.0;   // host samples per 48 kHz frame
            for (int ch = 0; ch < 2; ++ch) {
                auto& q = m_inFifo[ch];
                const float* in = buffer.getReadPointer(ch < nIn ? ch : 0);
                q.insert(q.end(), in, in + N);
                const int nOut = int(double(q.size()) / speed) - 2;
                if (nOut <= 0) continue;
                if (m_inTmp.size() < size_t(nOut)) m_inTmp.resize(size_t(nOut));
                size_t used = size_t(m_inInterp[ch].process(speed, q.data(), m_inTmp.data(), nOut));
                if (used > q.size()) used = q.size();
                q.erase(q.begin(), q.begin() + ptrdiff_t(used));
                dsp->pushAudioIn(ch, m_inTmp.data(), uint32_t(nOut));
            }
        }
    }

    const double ratio = 48000.0 / m_hostRate;
    const size_t have = m_srcL.size();
    const size_t need = size_t(std::ceil(double(N) * ratio)) + 4;
    const uint32_t toRender = need > have ? uint32_t(need - have) : 0u;
    if (m_tmpL.size() < toRender) { m_tmpL.resize(toRender); m_tmpR.resize(toRender); m_tmpFlags.resize(toRender); }

    // MIDI-CLOCK (2026-10-01, Tamas: with Global MIDI Clock = Ext the tempo went to 0 - a VST3 host sends no MIDI
    // clock, only its tempo): the host's tempo as F8 timing clocks, 24 per quarter, into MIDI IN at their sample.
    // Phase-locked to the host's ppq position while it plays; free-running at its tempo while it is stopped, so
    // the arpeggiator keeps time either way. Settings: on/off.
    // MIDI-CLOCK b (Tamas: the beat position too): the MS2000 receives F8, FA Start and FC Stop ("Arpeggiator stop")
    // with Clock = External/Auto - no Song Position (MIDI Implementation, RECOGNIZED REALTIME). So when the host
    // starts playing (or jumps, e.g. a loop), FA goes out AT ONCE, with a clock at the first sample of the block - the
    // clock phase is snapped to the host's position (to the nearest clock, < half a clock = 1/48 quarter) - so the
    // machine's beat 1 is where the host started (Tamas: waiting for the next quarter made the arp lag a beat);
    // when the host stops, FC. Settings.
    if (hostClock) {
        double bpm = 0.0, ppq = 0.0; bool playing = false;
        if (auto* ph = getPlayHead())
            if (auto pos = ph->getPosition()) {
                if (auto b = pos->getBpm()) bpm = *b;
                if (auto p = pos->getPpqPosition(); p && pos->getIsPlaying()) { ppq = *p; playing = true; }
            }
        if (bpm > 1.0) {
            const double tps = bpm / 60.0 * 24.0 / m_hostRate;            // clocks per host sample
            double t0 = playing ? ppq * 24.0 : m_clockTick;
            static const uint8_t f8 = 0xF8, fa = 0xFA, fc = 0xFC;
            const bool tr = transportMsgs.load();
            const bool start = playing && tr && (!m_wasPlaying || std::abs(t0 - m_clockTick) > 1.0);   // start or jump
            if (!playing && m_wasPlaying && tr) midi.addEvent(&fc, 1, 0);
            if (start) { t0 = std::round(t0); midi.addEvent(&fa, 1, 0); }   // beat 1 = this clock, now
            const double t1 = t0 + tps * double(N);
            for (double k = std::ceil(t0 - 1e-9); k < t1; k += 1.0)
                midi.addEvent(&f8, 1, juce::jlimit(0, N - 1, int((k - t0) / tps)));
            m_clockTick = t1;
            m_wasPlaying = playing;
        }
    }

    // MIDI IN: a host sample position -> the source frame it falls on in this render.
    m_midiIn.clear();
    for (const auto meta : midi) {
        const auto* raw = meta.data; const int len = meta.numBytes;
        if (len <= 0) continue;
        if (len > 3) { m_runner->sendMIDIData(raw, size_t(len)); continue; }   // SysEx: at the block start
        const double srcPos = double(meta.samplePosition) * ratio - double(have);
        uint32_t off = srcPos <= 0.0 ? 0u : uint32_t(srcPos);
        if (toRender > 0 && off >= toRender) off = toRender - 1;
        MS2000::Ms2kRunner::MidiEv ev{};
        ev.frame = off; ev.len = uint8_t(len);
        for (int i = 0; i < len; ++i) ev.data[i] = raw[i];
        m_midiIn.push_back(ev);
    }
    {   // 2026-10-14 MIDI-COLL instrument (capped): zero [MIDI-PUSH] prints though the SMF put
        // events into processBlock - where do they die? evs=0 here means the buffer was empty on
        // arrival (early-return dropped it); evs>0 with toRender>0 means they ride the render path.
        static unsigned n = 0;
        if (m_midiIn.size() > 0 || n < 6) { if (n < 24) { ++n;
            const auto& ev0 = m_midiIn.empty() ? MS2000::Ms2kRunner::MidiEv{} : m_midiIn.front();
            std::fprintf(stderr, "[MIDI-COLL] t=%.2f evs=%zu ev0.frame=%u toRender=%u have=%zu (print %u)\n",
                         double(m_frames.load(std::memory_order_relaxed)) / m_hostRate,
                         m_midiIn.size(), ev0.frame, toRender, have, n);
        } }
    }
    midi.clear();

    const uint64_t txBefore = dsp ? dsp->txFrames() : 0;
    m_outBytes.clear();
    if (toRender > 0) {
        static const bool rlog = std::getenv("MS2K_RENDERLOG") != nullptr;   // CPU-PC hunt: render cost per 50 ms
        const double rt0 = rlog ? juce::Time::getMillisecondCounterHiRes() : 0.0;
        m_runner->render(m_tmpL.data(), m_tmpR.data(), toRender, m_midiIn.data(), m_midiIn.size(), m_tmpFlags.data());
        if (rlog) {
            static double sum = 0.0, mx = 0.0, w0 = -1.0;
            const double ms = juce::Time::getMillisecondCounterHiRes() - rt0, t = double(m_frames.load()) / m_hostRate;
            sum += ms; mx = (std::max)(mx, ms);
            if (w0 < 0.0) w0 = t;
            if (t - w0 >= 0.05) {
                static const std::string p = juce::File::getSpecialLocation(juce::File::tempDirectory).getChildFile("ms2k_render.log").getFullPathName().toStdString();
                if (FILE* f = std::fopen(p.c_str(), "a")) { std::fprintf(f, "%8.3f %6.2f %6.2f\n", w0, sum, mx); std::fclose(f); }
                sum = mx = 0.0; w0 = t;
            }
        }
        m_srcL.insert(m_srcL.end(), m_tmpL.begin(), m_tmpL.begin() + toRender);
        m_srcR.insert(m_srcR.end(), m_tmpR.begin(), m_tmpR.begin() + toRender);
    } else {
        for (auto& e : m_midiIn) m_runner->sendMIDIData(e.data, e.len);
    }

    float* outL = buffer.getWritePointer(0);
    float* outR = buffer.getNumChannels() > 1 ? buffer.getWritePointer(1) : nullptr;
    size_t used = 0;
    if (std::abs(ratio - 1.0) < 1e-9) {
        used = size_t(N);
        std::copy(m_srcL.begin(), m_srcL.begin() + N, outL);
        if (outR) std::copy(m_srcR.begin(), m_srcR.begin() + N, outR);
    } else {
        used = size_t(m_interpL.process(ratio, m_srcL.data(), outL, N));
        if (outR) m_interpR.process(ratio, m_srcR.data(), outR, N);
    }
    if (used > m_srcL.size()) used = m_srcL.size();
    m_srcL.erase(m_srcL.begin(), m_srcL.begin() + ptrdiff_t(used));
    m_srcR.erase(m_srcR.begin(), m_srcR.begin() + ptrdiff_t(used));
    for (int ch = 2; ch < buffer.getNumChannels(); ++ch) buffer.clear(ch, 0, N);
    m_frames.fetch_add(uint64_t(N), std::memory_order_relaxed);
    const float g = m_gain.load(std::memory_order_relaxed);   // POWER/VOLUME
    if (g != 1.0f) for (int ch = 0; ch < juce::jmin(2, buffer.getNumChannels()); ++ch) buffer.applyGain(ch, 0, N, g);

    // MIDI OUT: the firmware's byte stream regrouped into messages (running status, system common,
    // realtime anywhere, SysEx F0..F7 whole), placed at the host position of the frame each byte belongs to.
    auto posOf = [&](uint64_t frame) {
        const double p = double(frame > txBefore ? frame - txBefore : 0) / ratio;
        return juce::jlimit(0, N - 1, int(p));
    };
    // HOSTDIAG-1 (R2): MS2K_HOSTDIAG=1 also logs every MIDI OUT message handed to the host; MS2K_NOMIDIOUT=1
    // keeps them from the host altogether (A/B for the VSTHost Demo -> EXIT freeze: the host stops calling us).
    static const bool s_outDiag = [] { const char* e = std::getenv("MS2K_HOSTDIAG"); return e && *e && *e != '0'; }();
    static const bool s_noOut = [] { const char* e = std::getenv("MS2K_NOMIDIOUT"); return e && *e && *e != '0'; }();
    const bool sysexToHost = sysexOut.load(std::memory_order_relaxed);
    auto emitOut = [&](const uint8_t* d, int len, int at) {
        if (s_outDiag) {
            if (len == 1 && d[0] >= 0xF8) m_diagRt[d[0] - 0xF8].fetch_add(1, std::memory_order_relaxed);
            else {
                const uint32_t w = m_diagOutW.load(std::memory_order_relaxed);
                auto& m = m_diagOut[w & 255];
                m.blk = m_blocks.load(std::memory_order_relaxed); m.len = uint8_t(juce::jmin(len, 255));
                for (int i = 0; i < 7; ++i) m.b[i] = i < len ? d[i] : 0;
                m_diagOutW.store(w + 1, std::memory_order_release);
            }
        }
        if (s_noOut) return;
        // VSTHOST-SYSEX-1 (2026-10-08): Hermann Seib's VSTHost stops calling processBlock for good in the very block
        // in which a VST3 plugin hands it a SysEx output event (measured: blocks frozen at 3130, the block that
        // carried F0 42 30 58 4E 00 00 F7 - the firmware's mode message on Demo -> EXIT; F8/FE before it passed).
        // Cubase takes the same event. A Settings switch (sysexOut, default ON) decides; no host detection.
        if (len > 1 && d[0] == 0xF0 && !sysexToHost) return;
        midi.addEvent(d, len, at);
    };
    for (const auto& ob : m_outBytes) {
        const uint8_t b = ob.b; const int pos = posOf(ob.frame);
        if (b >= 0xF8) { emitOut(&b, 1, pos); continue; }
        if (b == 0xF0) { m_outSysex = true; m_sysex.assign(1, b); m_outStatus = 0; continue; }
        if (m_outSysex) {
            if (b == 0xF7) { m_sysex.push_back(b); emitOut(m_sysex.data(), int(m_sysex.size()), pos); m_outSysex = false; m_sysex.clear(); continue; }
            if (b & 0x80) { m_outSysex = false; m_sysex.clear(); }
            else { m_sysex.push_back(b); continue; }
        }
        if (b & 0x80) {
            m_outStatus = 0; m_outHave = 0;
            if (b < 0xF0) { m_outStatus = b; m_outNeed = ((b & 0xE0) == 0xC0) ? 1 : 2; m_outMsg[0] = b; }
            else if (b == 0xF1 || b == 0xF3) { m_outStatus = b; m_outNeed = 1; m_outMsg[0] = b; }
            else if (b == 0xF2) { m_outStatus = b; m_outNeed = 2; m_outMsg[0] = b; }
            else if (b == 0xF6) emitOut(&b, 1, pos);
            continue;
        }
        if (!m_outStatus) continue;
        m_outMsg[1 + m_outHave++] = b;
        if (m_outHave == m_outNeed) {
            emitOut(m_outMsg, 1 + m_outNeed, pos);
            m_outHave = 0;
            if (m_outStatus >= 0xF0) m_outStatus = 0;
        }
    }
}

// ---- SETTINGS-1: user defaults ----
// Until now the Settings switches lived only in the project chunk, so a new instance (and the restart that
// "DSP on a second core" needs) always came up with the built-in defaults: hostClock + transportMsgs on, the rest off.
static juce::PropertiesFile::Options settingsOptions()
{
    juce::PropertiesFile::Options o;
    o.applicationName = MS2K_PLUGIN_NAME;
    o.filenameSuffix = "settings";
    o.folderName = MS2K_PLUGIN_NAME;
    o.osxLibrarySubFolder = "Application Support";
    return o;
}

void Ms2kProcessor::loadGlobalSettings()
{
    juce::PropertiesFile p(settingsOptions());
    mic2 = p.getBoolValue("mic2", mic2);
    dac20 = p.getBoolValue("dac20", dac20);
    hostClock = p.getBoolValue("hostClock", hostClock.load());
    transportMsgs = p.getBoolValue("transportMsgs", transportMsgs.load());
    knobFollow = p.getBoolValue("knobFollow", knobFollow.load());
    dspThread = p.getBoolValue("dspThread", dspThread.load());
    sysexOut = p.getBoolValue("sysexOut", sysexOut.load());
    powerSwitch = p.getBoolValue("powerSwitch", powerSwitch.load());
    boostDb = juce::jlimit(0, 12, p.getIntValue("boostDb", boostDb.load()));
    editorWDefault = p.getIntValue("editorW", 0);
}

void Ms2kProcessor::saveGlobalSettings() const
{
    juce::PropertiesFile p(settingsOptions());
    p.setValue("mic2", mic2);
    p.setValue("dac20", dac20);
    p.setValue("hostClock", hostClock.load());
    p.setValue("transportMsgs", transportMsgs.load());
    p.setValue("knobFollow", knobFollow.load());
    p.setValue("dspThread", dspThread.load());
    p.setValue("sysexOut", sysexOut.load());
    p.setValue("powerSwitch", powerSwitch.load());
    p.setValue("boostDb", boostDb.load());
    if (editorWDefault >= 700) p.setValue("editorW", editorWDefault);
    p.saveIfNeeded();
}

// ---- plugin state (VST3-2) ----
// A ValueTree "MS2000R": v=4, knobs = 32 positions "a,b,..", in1/in2/volume, mic2/dac20, editorW/editorTab,
// flashMask (sectors SA0..SA18 not factory any more) and flash = those sectors' bytes in SA order, gzipped.
// The complete live edit buffer and its program slot are saved too, so the project recalls the audible program.
// globalData holds the live GLOBAL working buffer, including changes that have not been written to flash.
// audioInThru preserves the one GLOBAL option that the hardware deliberately resets at every power-on.
// screenKeys holds safe front-panel navigation presses, replayed after the program so the firmware restores its LCD page.
void Ms2kProcessor::getStateInformation(juce::MemoryBlock& dest)
{
    juce::ValueTree t("MS2000R");
    t.setProperty("v", 4, nullptr);
    juce::String k;
    for (int i = 0; i < 32; ++i) k << (i ? "," : "") << int(knobs[i / 8][i % 8]);
    t.setProperty("knobs", k, nullptr);
    t.setProperty("dials", juce::String(int(dial[0])) + "," + juce::String(int(dial[1])) + "," + juce::String(int(dial[2])), nullptr);   // microKORG
    t.setProperty("in1", in1, nullptr); t.setProperty("in2", in2, nullptr); t.setProperty("volume", volume, nullptr);
    t.setProperty("mic2", mic2, nullptr); t.setProperty("dac20", dac20, nullptr);
    t.setProperty("editorW", editorW, nullptr); t.setProperty("editorTab", editorTab, nullptr);
    t.setProperty("hostClock", hostClock.load(), nullptr);
    t.setProperty("transportMsgs", transportMsgs.load(), nullptr);
    t.setProperty("knobFollow", knobFollow.load(), nullptr);
    t.setProperty("dspThread", dspThread.load(), nullptr);
    t.setProperty("sysexOut", sysexOut.load(), nullptr);
    t.setProperty("powerSwitch", powerSwitch.load(), nullptr);
    t.setProperty("boostDb", boostDb.load(), nullptr);
    t.setProperty("libraryPath", libraryPath, nullptr);
    std::vector<uint8_t> edit;
    int program = -1;
    {
        std::lock_guard<std::mutex> l(m_editBufferMx);
        if (m_restoreEditPending || m_restoreEditActive) {
            edit = m_projectEditBuffer;
            program = m_projectProgram;
        }
    }
    if (edit.empty() && m_runner) {
        edit.resize(kProgramBytes);
        for (size_t i = 0; i < edit.size(); ++i)
            edit[i] = m_runner->getEmulator().peekExternal(editBufferAddr() + uint32_t(i));
        if (!validEditBuffer(edit)) edit.clear();
        else program = findProgram(edit, m_runner->getEmulator().getFlashROM().data());
    }
    if (validEditBuffer(edit)) {
        juce::MemoryBlock mb(edit.data(), edit.size());
        t.setProperty("editBuffer", mb, nullptr);
        if (program >= 0) t.setProperty("program", program, nullptr);
        std::lock_guard<std::mutex> l(m_editBufferMx);
        m_projectEditBuffer = edit;
        m_projectProgram = program;
    }
    std::vector<uint8_t> global;
    if (m_runner) {
        global.resize(kGlobalBytes);
        for (size_t i = 0; i < global.size(); ++i)
            global[i] = m_runner->getEmulator().peekExternal(globalBufferAddr() + uint32_t(i));
        if (!validGlobalData(global)) global.clear();
        else { std::lock_guard<std::mutex> l(m_globalDataMx); if (m_sysexForced) global[kGlobalSysExByte] &= 0x7Fu; }   // STATE-RECALL-2
    }
    if (global.empty()) {
        std::lock_guard<std::mutex> l(m_globalDataMx);
        global = m_projectGlobalData;
    }
    if (validGlobalData(global)) {
        t.setProperty("globalData", juce::MemoryBlock(global.data(), global.size()), nullptr);
        std::lock_guard<std::mutex> l(m_globalDataMx);
        m_projectGlobalData = global;
    }
    bool audioInThru = false;
    {
        std::lock_guard<std::mutex> l(m_globalDataMx);
        audioInThru = m_projectAudioInThru;
    }
    t.setProperty("audioInThru", audioInThru, nullptr);
    {
        std::lock_guard<std::mutex> l(m_screenMx);
        if (!m_screenKeys.empty()) {
            juce::MemoryBlock mb(m_screenKeys.data(), m_screenKeys.size());
            t.setProperty("screenKeys", mb, nullptr);
        }
    }
    if (m_runner) {
        const auto lcd = m_runner->getLcdGuiSnapshot();
        uint8_t raw[34]{};
        std::copy(lcd.line0, lcd.line0 + 16, raw);
        std::copy(lcd.line1, lcd.line1 + 16, raw + 16);
        raw[32] = uint8_t(lcd.curLine);
        raw[33] = uint8_t(lcd.curCol);
        t.setProperty("lcd", juce::MemoryBlock(raw, sizeof raw), nullptr);
    }
    uint32_t mask = 0; const uint8_t* img = nullptr;
    if (m_runner) { auto& f = m_runner->getEmulator().getFlashROM(); mask = f.stateMask(); img = f.data(); }
    else if (m_haveProjectFlash && m_projectMask) { mask = m_projectMask; img = m_projectImage.data(); }
    t.setProperty("flashMask", int(mask), nullptr);
    if (mask && img) {
        juce::MemoryOutputStream raw;
        {
            juce::GZIPCompressorOutputStream gz(raw, 9);
            for (uint32_t sa = 0; sa < MS2000::FlashROM::NUM_SECTORS; ++sa) {
                uint32_t s = 0, e = 0;
                if ((mask & (1u << sa)) && MS2000::FlashROM::sectorRange(sa, s, e)) gz.write(img + s, e - s + 1);
            }
        }
        t.setProperty("flash", raw.getMemoryBlock(), nullptr);
    }
    juce::MemoryOutputStream out(dest, false);
    t.writeToStream(out);
}

void Ms2kProcessor::setStateInformation(const void* data, int size)
{
    const juce::ValueTree t = juce::ValueTree::readFromData(data, size_t(size));
    if (!t.hasType("MS2000R")) return;
    juce::StringArray k; k.addTokens(t.getProperty("knobs").toString(), ",", "");
    for (int i = 0; i < 32 && i < k.size(); ++i) knobs[i / 8][i % 8] = uint16_t(juce::jlimit(0, 1023, k[i].getIntValue()));
    juce::StringArray dl; dl.addTokens(t.getProperty("dials").toString(), ",", "");
    for (int i = 0; i < 3 && i < dl.size(); ++i) dial[i] = uint8_t(juce::jlimit(0, i == 2 ? 7 : 10, dl[i].getIntValue()));
    in1 = float(double(t.getProperty("in1", 1.0))); in2 = float(double(t.getProperty("in2", 1.0)));
    volume = float(double(t.getProperty("volume", 1.0)));
    mic2 = bool(t.getProperty("mic2", false)); dac20 = bool(t.getProperty("dac20", false));
    editorW = int(t.getProperty("editorW", 0)); editorTab = int(t.getProperty("editorTab", 0));
    hostClock = bool(t.getProperty("hostClock", true));
    transportMsgs = bool(t.getProperty("transportMsgs", true));
    knobFollow = bool(t.getProperty("knobFollow", false));
    dspThread = bool(t.getProperty("dspThread", false));
    sysexOut = bool(t.getProperty("sysexOut", sysexOut.load()));
    powerSwitch = bool(t.getProperty("powerSwitch", powerSwitch.load()));
    boostDb = juce::jlimit(0, 12, int(t.getProperty("boostDb", boostDb.load())));
    libraryPath = t.getProperty("libraryPath", "").toString();
    {
        std::lock_guard<std::mutex> l(m_editBufferMx);
        m_projectEditBuffer.clear();
        if (const auto* mb = t.getProperty("editBuffer").getBinaryData(); mb && mb->getSize() == kProgramBytes)
            m_projectEditBuffer.assign(static_cast<const uint8_t*>(mb->getData()), static_cast<const uint8_t*>(mb->getData()) + mb->getSize());
        if (!validEditBuffer(m_projectEditBuffer)) m_projectEditBuffer.clear();
        m_projectProgram = juce::jlimit(-1, 127, int(t.getProperty("program", -1)));
        m_restoreEditPending = !m_projectEditBuffer.empty();
        m_restoreEditActive = false;
    }
    std::vector<uint8_t> global;
    if (const auto* mb = t.getProperty("globalData").getBinaryData(); mb && mb->getSize() == kGlobalBytes)
        global.assign(static_cast<const uint8_t*>(mb->getData()), static_cast<const uint8_t*>(mb->getData()) + mb->getSize());
    if (!validGlobalData(global)) global.clear();
    bool sameGlobal = true;
    if (m_runner && !global.empty()) {
        for (size_t i = 0; i < global.size() && sameGlobal; ++i)
            sameGlobal = global[i] == m_runner->getEmulator().peekExternal(globalBufferAddr() + uint32_t(i));
    }
    const bool audioInThru = bool(t.getProperty("audioInThru", false));
    bool sameAudioInThru = true;
    {
        std::lock_guard<std::mutex> l(m_globalDataMx);
        sameAudioInThru = audioInThru == m_projectAudioInThru;
        m_projectGlobalData = std::move(global);
        m_projectAudioInThru = audioInThru;
        m_restoreAudioInThruIndex = 0;
        m_restoreAudioInThruPending = false;
        m_restoreAudioInThruDown = false;
        m_restoreAudioInThruDelay = 0;
    }
    {
        std::lock_guard<std::mutex> l(m_screenMx);
        if (m_restoreScreenDown && m_runner && m_restoreScreenIndex + 1 < m_screenKeys.size())
            m_runner->getEmulator().setPanelSwitch(m_screenKeys[m_restoreScreenIndex], m_screenKeys[m_restoreScreenIndex + 1], false);
        m_screenKeys.clear();
        if (const auto* mb = t.getProperty("screenKeys").getBinaryData(); mb && mb->getSize() <= 128 && (mb->getSize() & 1u) == 0) {
            const auto* p = static_cast<const uint8_t*>(mb->getData());
            bool valid = true;
            for (size_t i = 0; i < mb->getSize(); i += 2)
                valid = valid && isSafeScreenKey(p[i], p[i + 1]);
            if (valid) m_screenKeys.assign(p, p + mb->getSize());
        }
        m_restoreScreenIndex = 0;
        m_restoreScreenDown = false;
        m_restoreScreenDelay = 2;
        m_restoreScreenPending = !m_screenKeys.empty();
    }
    syncParams();                                        // AUTOMATION-1: the parameters show this project's panel

    // the flash this project's machine had
    const uint32_t mask = uint32_t(int(t.getProperty("flashMask", 0))) & ((1u << MS2000::FlashROM::NUM_SECTORS) - 1u);
    std::vector<uint8_t> img;
    if (mask) {
        if (const auto* mb = t.getProperty("flash").getBinaryData()) {
            juce::MemoryInputStream mi(*mb, false);
            juce::GZIPDecompressorInputStream gz(mi);
            img.assign(MS2000::FlashROM::FLASH_SIZE, 0xFF);
            bool ok = true;
            for (uint32_t sa = 0; sa < MS2000::FlashROM::NUM_SECTORS && ok; ++sa) {
                uint32_t s = 0, e = 0;
                if ((mask & (1u << sa)) && MS2000::FlashROM::sectorRange(sa, s, e))
                    ok = gz.read(img.data() + s, int(e - s + 1)) == int(e - s + 1);
            }
            if (!ok) { setStatus("The project's flash state is damaged - not loaded."); applyPanel(); return; }
        } else { applyPanel(); return; }
    }
    bool same = false;
    if (m_runner) {
        const auto& f = m_runner->getEmulator().getFlashROM();
        same = f.stateMask() == mask;
        for (uint32_t sa = 0; sa < MS2000::FlashROM::NUM_SECTORS && same; ++sa) {
            uint32_t s = 0, e = 0;
            if ((mask & (1u << sa)) && MS2000::FlashROM::sectorRange(sa, s, e))
                same = std::equal(img.begin() + s, img.begin() + e + 1, f.data() + s);
        }
    }
    m_haveProjectFlash = true; m_projectMask = mask; m_projectImage = std::move(img);
    if (m_runner && (!same || !sameGlobal || !sameAudioInThru)) {                 // a different machine: power cycle it with this flash
        std::lock_guard<std::mutex> l(m_machineMx);
        stopMachine();
        clearStreams();
        if (!m_poweredOff) startMachine();
    } else {
        applyPanel();
    }
}

juce::AudioProcessorEditor* Ms2kProcessor::createEditor() { return new Ms2kEditor(*this); }

juce::AudioProcessor* JUCE_CALLTYPE createPluginFilter() { return new Ms2kProcessor(); }
