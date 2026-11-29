// syx_tool.h - SYX-1 (2026-10-01): .syx import and program-bank export through the machine's own MIDI.
//
// Nothing here writes the machine's memory: a .syx file is sent into the emulated MIDI IN and the FIRMWARE
// receives it and stores it (flash), exactly as the unit does from an editor; its answers on MIDI OUT say how
// it went. Protocol: docs/MS2000_MIDIimp.TXT (KORG MS2000 MIDI Implementation, a text file):
//   - Device Inquiry F0 7E 7F 06 01 F7 ("Any Channel") -> Identity Reply F0 7E 0g 06 02 42 58 00 ..: g = the
//     machine's Global MIDI channel. A dump only reaches it on that channel, so every MS2000 message of the file
//     (F0 42 3x 58 ..) gets 3g before it is sent.
//   - Every dump received -> F0 42 3g 58 23 F7 (DATA LOAD COMPLETED) or 24 (DATA LOAD ERROR, "ex. protect");
//     26 = DATA FORMAT ERROR. The messages are sent one by one, each after the answer to the one before.
//   - Export: PROGRAM DATA DUMP REQUEST F0 42 3g 58 1C F7 -> F0 42 3g 58 4C <37157 bytes> F7 (all 128 programs).
// The emulated SCI1 serialises MIDI IN at 31,250 baud (320 us a byte), so a whole bank takes ~12 s of machine
// time - the queue can be filled at once. Thread use: feed() from the thread that runs the machine (the MIDI OUT
// sink), everything else from one UI thread.
#pragma once
#include <cstdint>
#include <cstdio>
#include <chrono>
#include <functional>
#include <mutex>
#include <string>
#include <vector>
#include <deque>
#include <algorithm>

namespace MS2000 {

bool ms2kModelK();   // core/h8s2350_emulator.cpp: the microKORG (PRG-1: only it reads Sound Editor .prg files)

class SyxTool {
public:
    using Send = std::function<void(const uint8_t*, size_t)>;
    void setSend(Send s) { m_send = std::move(s); }
    // SYX-1b: what the timeouts are measured in. Default the wall clock; the plugin gives the machine's own time
    // (frames played / rate): a host that runs the plugin slower than real time, or not at all for a while
    // (VSTHost: "No answer in time" for a bank the same plugin loads in 13.3 s machine time), must not time out.
    void setClock(std::function<double()> c) { m_clock = std::move(c); }

    // a byte of the firmware's MIDI OUT (TDR1); only whole SysEx messages are kept
    void feed(uint8_t b)
    {
        if (b >= 0xF8) return;                             // realtime may sit inside SysEx
        std::lock_guard<std::mutex> l(m_mx);
        if (b == 0xF0) { m_cur.assign(1, b); m_in = true; return; }
        if (!m_in) return;
        if (b == 0xF7) { m_cur.push_back(b); m_rx.push_back(std::move(m_cur)); m_cur.clear(); m_in = false; return; }
        if (b & 0x80) { m_in = false; m_cur.clear(); return; }
        m_cur.push_back(b);
    }

    bool busy() const { return m_st != Idle; }
    std::string status() const { return m_status; }

    // Loads a .syx file (microKORG: or a Sound Editor .prg) and starts sending its MS2000 messages. False (and a
    // status) if it has none.
    bool startImport(const std::string& path)
    {
        if (busy()) return false;
        std::vector<uint8_t> f;
        if (!readSysex(path, f, m_status)) return false;
        m_msgs.clear();
        size_t skipped = 0;
        for (size_t i = 0; i < f.size();) {
            if (f[i] != 0xF0) { ++i; continue; }
            size_t j = i + 1;
            while (j < f.size() && f[j] != 0xF7 && !(f[j] & 0x80)) ++j;
            if (j >= f.size() || f[j] != 0xF7) { ++skipped; i = j; continue; }   // not a whole message
            std::vector<uint8_t> m(f.begin() + ptrdiff_t(i), f.begin() + ptrdiff_t(j) + 1);
            if (m.size() >= 6 && m[1] == 0x42 && (m[2] & 0xF0) == 0x30 && m[3] == 0x58) m_msgs.push_back(std::move(m));
            else ++skipped;
            i = j + 1;
        }
        if (m_msgs.empty()) { m_status = noProgramsMessage(f, "No MS2000 SysEx in " + path); return false; }
        m_name = baseName(path); m_next = 0; m_skipped = skipped; m_program = -1;
        begin(Import);
        return true;
    }

    // LIBRARY-1: one program (254 bytes, TABLE 1) into the EDIT BUFFER as CURRENT PROGRAM DATA DUMP (40) - the
    // machine's memory is not touched; WRITE on the panel stores it like any edit.
    bool startProgram(const std::vector<uint8_t>& prog, const std::string& name, int program = -1)
    {
        if (busy() || prog.size() != 254) return false;
        std::vector<uint8_t> m = { 0xF0, 0x42, 0x30, 0x58, 0x40 };
        const auto enc = encode7(prog); m.insert(m.end(), enc.begin(), enc.end()); m.push_back(0xF7);
        m_msgs.assign(1, m); m_name = name; m_next = 0; m_skipped = 0;
        m_program = program >= 0 && program < 128 ? program : -1;
        begin(Import);
        return true;
    }

    // LIBRARY-1: the programs of a .syx file - a PROGRAM DATA DUMP (4C, 128 x 254 bytes), an ALL DATA DUMP (50,
    // the same + Global) or a CURRENT PROGRAM DATA DUMP (40, one). Names = bytes 0-11 of each (TABLE 1).
    struct Program { std::string name; std::vector<uint8_t> data; };
    static bool parsePrograms(const std::string& path, std::vector<Program>& out, std::string& err)
    {
        out.clear();
        std::vector<uint8_t> f;
        if (!readSysex(path, f, err)) return false;
        for (size_t i = 0; i + 6 < f.size(); ++i) {
            if (f[i] != 0xF0 || f[i + 1] != 0x42 || (f[i + 2] & 0xF0) != 0x30 || f[i + 3] != 0x58) continue;
            size_t j = i + 5; while (j < f.size() && f[j] != 0xF7) ++j;
            if (j >= f.size()) break;
            const uint8_t fn = f[i + 4];
            const auto d = decode7(std::vector<uint8_t>(f.begin() + ptrdiff_t(i) + 5, f.begin() + ptrdiff_t(j)));
            const size_t count = fn == 0x40 ? 1 : (fn == 0x4C || fn == 0x50) ? 128 : 0;
            for (size_t k = 0; k < count && (k + 1) * 254 <= d.size(); ++k) {
                Program p; p.data.assign(d.begin() + ptrdiff_t(k * 254), d.begin() + ptrdiff_t((k + 1) * 254));
                for (int c = 0; c < 12; ++c) { const uint8_t ch = p.data[size_t(c)]; p.name += (ch >= 0x20 && ch < 0x7F) ? char(ch) : ' '; }
                while (!p.name.empty() && p.name.back() == ' ') p.name.pop_back();
                out.push_back(std::move(p));
            }
            i = j;
        }
        if (out.empty()) { err = noProgramsMessage(f, "No MS2000 programs in " + baseName(path)); return false; }
        return true;
    }

    // PRG-1: a file's bytes as SysEx. A .prg of the microKORG Sound Editor is a Standard MIDI File whose track
    // holds one SysEx event (MThd, MTrk, delta 0, F0 <varlen length> 42 3g 58 40 <291 bytes> F7, end of track):
    // its events become raw F0 .. F7 messages here. MIDI files are read only by the microKORG.
    static bool readSysex(const std::string& path, std::vector<uint8_t>& f, std::string& err)
    {
        f.clear();
        if (FILE* fp = std::fopen(path.c_str(), "rb")) {
            uint8_t buf[4096]; size_t n;
            while ((n = std::fread(buf, 1, sizeof buf, fp)) > 0) f.insert(f.end(), buf, buf + n);
            std::fclose(fp);
        } else { err = "Cannot open " + path; return false; }
        if (f.size() >= 4 && f[0] == 'M' && f[1] == 'T' && f[2] == 'h' && f[3] == 'd') {
            if (!ms2kModelK()) { err = baseName(path) + " is a MIDI file (a microKORG Sound Editor .prg?) - only the microKORG loads those"; return false; }
            std::vector<uint8_t> s;
            if (!smfSysex(f, s)) { err = "Cannot read the MIDI file " + baseName(path); return false; }
            f.swap(s);
        }
        return true;
    }
    // The SysEx events of a Standard MIDI File, concatenated (F7 continuation packets joined to their F0).
    static bool smfSysex(const std::vector<uint8_t>& d, std::vector<uint8_t>& out)
    {
        auto be32 = [&d](size_t p) { return uint32_t(d[p]) << 24 | uint32_t(d[p + 1]) << 16 | uint32_t(d[p + 2]) << 8 | d[p + 3]; };
        auto varlen = [&d](size_t& p, size_t end, uint32_t& v) {
            v = 0;
            for (int k = 0; k < 4; ++k) { if (p >= end) return false; const uint8_t b = d[p++]; v = v << 7 | (b & 0x7F); if (!(b & 0x80)) return true; }
            return false;
        };
        if (d.size() < 14) return false;
        size_t p = 8 + size_t(be32(4));
        bool inSysex = false;
        while (p + 8 <= d.size()) {
            const bool track = d[p] == 'M' && d[p + 1] == 'T' && d[p + 2] == 'r' && d[p + 3] == 'k';
            const size_t end = (std::min)(d.size(), p + 8 + size_t(be32(p + 4)));   // () : windows.h's min macro
            p += 8;
            if (!track) { p = end; continue; }
            uint8_t running = 0;
            while (p < end) {
                uint32_t v;
                if (!varlen(p, end, v) || p >= end) break;               // delta time
                uint8_t st = d[p];
                if (st & 0x80) ++p; else st = running;
                if (st == 0xFF) {                                        // meta event
                    if (p >= end) return false;
                    const uint8_t type = d[p++];
                    if (!varlen(p, end, v)) return false;
                    p += v;
                    if (type == 0x2F) break;                             // end of track
                } else if (st == 0xF0 || st == 0xF7) {
                    if (!varlen(p, end, v) || p + v > end) return false;
                    if (st == 0xF0) { out.push_back(0xF0); inSysex = true; }
                    if (inSysex) out.insert(out.end(), d.begin() + ptrdiff_t(p), d.begin() + ptrdiff_t(p + v));
                    if (v && d[p + v - 1] == 0xF7) inSysex = false;
                    p += v;
                } else if (st >= 0x80 && st < 0xF0) {                    // channel message
                    running = st;
                    p += (st & 0xF0) == 0xC0 || (st & 0xF0) == 0xD0 ? 1 : 2;
                } else return false;
            }
            p = end;
        }
        return true;
    }
    // Why a file gave no programs: a microKORG S dump (F0 42 3g 00 01 40) is a different model.
    static std::string noProgramsMessage(const std::vector<uint8_t>& f, const std::string& otherwise)
    {
        for (size_t i = 0; i + 5 < f.size(); ++i)
            if (f[i] == 0xF0 && f[i + 1] == 0x42 && (f[i + 2] & 0xF0) == 0x30 && f[i + 3] == 0x00 && f[i + 4] == 0x01 && f[i + 5] == 0x40)
                return "This file holds microKORG S programs - the microKORG S is not emulated";
        return otherwise;
    }
    // NOTE 6: 7 data bytes <-> 8 MIDI bytes (the first carries the 7 top bits, b0 = the first byte's)
    static std::vector<uint8_t> decode7(const std::vector<uint8_t>& m)
    {
        std::vector<uint8_t> d;
        for (size_t i = 0; i < m.size(); i += 8) {
            const uint8_t hi = m[i];
            for (size_t k = 1; k < 8 && i + k < m.size(); ++k) d.push_back(uint8_t(m[i + k] | (((hi >> (k - 1)) & 1) << 7)));
        }
        return d;
    }
    static std::vector<uint8_t> encode7(const std::vector<uint8_t>& d)
    {
        std::vector<uint8_t> m;
        for (size_t i = 0; i < d.size(); i += 7) {
            uint8_t hi = 0; const size_t n = std::min<size_t>(7, d.size() - i);
            for (size_t k = 0; k < n; ++k) hi |= uint8_t(((d[i + k] >> 7) & 1) << k);
            m.push_back(hi);
            for (size_t k = 0; k < n; ++k) m.push_back(uint8_t(d[i + k] & 0x7F));
        }
        return m;
    }

    // Requests all 128 programs and writes them to path when they arrive.
    bool startExport(const std::string& path)
    {
        if (busy()) return false;
        m_exportPath = path; m_name = baseName(path); m_program = -1;
        begin(Export);
        return true;
    }

    // Drive it: call a few times a second from the UI thread.
    void poll()
    {
        if (m_st == Idle) return;
        std::deque<std::vector<uint8_t>> rx;
        { std::lock_guard<std::mutex> l(m_mx); rx.swap(m_rx); }
        const double t = now() - m_t0;
        for (auto& m : rx) {
            if (m_st == Inquiry && m.size() >= 8 && m[1] == 0x7E && m[3] == 0x06 && m[4] == 0x02 && m[5] == 0x42 && m[6] == 0x58) {
                m_ch = m[2] & 0x0F;
                if (m_mode == Import) sendNext(); else requestBank();
                return;
            }
            if (m.size() < 5 || m[1] != 0x42 || m[3] != 0x58) continue;
            const uint8_t fn = m[4];
            if (m_st == WaitAck && (fn == 0x23 || fn == 0x24 || fn == 0x26)) {
                if (fn != 0x23) { finish(std::string("The MS2000 answered ") + (fn == 0x24 ? "DATA LOAD ERROR (memory protect on? GLOBAL)" : "DATA FORMAT ERROR")
                                      + " to message " + std::to_string(m_next) + " of " + m_name); return; }
                if (m_next < m_msgs.size()) { sendNext(); return; }
                finish("Loaded " + m_name + ": the MS2000 answered DATA LOAD COMPLETED" + (m_msgs.size() > 1 ? " to all " + std::to_string(m_msgs.size()) + " messages" : "")
                       + (m_skipped ? " (" + std::to_string(m_skipped) + " other messages left out)" : ""));
                return;
            }
            if (m_st == WaitDump && fn == 0x4C) {
                bool ok = false;
                if (FILE* fp = std::fopen(m_exportPath.c_str(), "wb")) { ok = std::fwrite(m.data(), 1, m.size(), fp) == m.size(); std::fclose(fp); }
                finish(ok ? "Saved all 128 programs to " + m_name + " (" + std::to_string(m.size()) + " bytes)" : "Could not write " + m_exportPath);
                return;
            }
            if (m_st == WaitDump && fn == 0x24) { finish("The MS2000 answered DATA LOAD ERROR to the dump request"); return; }
        }
        if (m_st == Inquiry && t > 3.0) { finish("No answer to the Device Inquiry - is the machine running?"); return; }
        if ((m_st == WaitAck || m_st == WaitDump) && t > m_deadline) { finish("No answer from the MS2000 in time (" + m_name + ")"); return; }
        if (m_st == WaitAck) { char b[160]; std::snprintf(b, sizeof b, "Loading %s: message %zu of %zu, %.0f of ~%.0f s",
                                                          m_name.c_str(), m_next, m_msgs.size(), t, m_expect); m_status = b; }
        if (m_st == WaitDump) { char b[160]; std::snprintf(b, sizeof b, "Receiving the programs: %.0f of ~12 s", t); m_status = b; }
    }

private:
    enum Mode { Import, Export };
    enum St { Idle, Inquiry, WaitAck, WaitDump };
    double now() const { return m_clock ? m_clock() : std::chrono::duration<double>(std::chrono::steady_clock::now().time_since_epoch()).count(); }
    static std::string baseName(const std::string& p) { const auto k = p.find_last_of("\\/"); return k == std::string::npos ? p : p.substr(k + 1); }
    void send(const std::vector<uint8_t>& m) { if (m_send) m_send(m.data(), m.size()); }
    void begin(Mode md)
    {
        { std::lock_guard<std::mutex> l(m_mx); m_rx.clear(); }
        m_mode = md; m_st = Inquiry; m_t0 = now();
        m_status = "Asking the MS2000 for its MIDI channel...";
        send({ 0xF0, 0x7E, 0x7F, 0x06, 0x01, 0xF7 });
    }
    void sendNext()
    {
        if (m_program >= 0) {
            send({ uint8_t(0xC0 | m_ch), uint8_t(m_program) });
            m_program = -1;
        }
        auto m = m_msgs[m_next++];
        m[2] = uint8_t(0x30 | m_ch);
        m_expect = double(m.size()) * 10.0 / 31250.0;                // the line time
        m_deadline = m_expect + 30.0; m_t0 = now(); m_st = WaitAck;
        send(m);
    }
    void requestBank()
    {
        m_deadline = 45.0; m_t0 = now(); m_st = WaitDump;
        send({ 0xF0, 0x42, uint8_t(0x30 | m_ch), 0x58, 0x1C, 0xF7 });
    }
    void finish(const std::string& s) { m_status = s; m_st = Idle; }

    Send m_send;
    std::function<double()> m_clock;
    std::mutex m_mx;
    std::vector<uint8_t> m_cur; bool m_in = false;
    std::deque<std::vector<uint8_t>> m_rx;
    Mode m_mode = Import; St m_st = Idle;
    std::vector<std::vector<uint8_t>> m_msgs; size_t m_next = 0, m_skipped = 0;
    uint8_t m_ch = 0;
    int m_program = -1;
    double m_t0 = 0, m_deadline = 0, m_expect = 0;
    std::string m_status, m_name, m_exportPath;
};

} // namespace MS2000
