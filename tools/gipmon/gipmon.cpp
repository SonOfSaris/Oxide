// gipmon: read-only monitor for the Windows \\.\XboxGIP interface.
//
// Opens the interface that xboxgip.sys exposes, asks the driver to re-announce
// already-connected devices to this process, then logs and decodes every GIP
// message it receives. It never writes to the interface.
//
// Message framing and field layouts come from TheNathannator's XboxGIP notes
// and the xone Linux driver; see tools/gipmon/README.md.

#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <shellapi.h>

#include <atomic>
#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <deque>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#pragma comment(lib, "user32.lib")
#pragma comment(lib, "gdi32.lib")
#pragma comment(lib, "shell32.lib")
#pragma comment(linker, "\"/manifestdependency:type='win32' name='Microsoft.Windows.Common-Controls' version='6.0.0.0' processorArchitecture='*' publicKeyToken='6595b64144ccf1df' language='*'\"")

namespace {

// ---------------------------------------------------------------------------
// GIP interface constants
// ---------------------------------------------------------------------------

constexpr wchar_t kGipPath[] = L"\\\\.\\XboxGIP";

// CTL_CODE(0x4000, 0x734, METHOD_BUFFERED, FILE_ANY_ACCESS). Makes xboxgip.sys
// re-send arrival and descriptor messages for connected devices to this handle.
constexpr DWORD kIoctlReenumerate = 0x40001CD0;

constexpr size_t kHeaderSize = 20;

enum : uint8_t {
    kCmdAck = 0x01,
    kCmdAnnounce = 0x02,
    kCmdStatus = 0x03,
    kCmdIdentify = 0x04,
    kCmdPower = 0x05,
    kCmdAuth = 0x06,
    kCmdVirtualKey = 0x07,
    kCmdAudioCtrl = 0x08,
    kCmdRumble = 0x09,
    kCmdLed = 0x0A,
    kCmdHidReport = 0x0B,
    kCmdFirmware = 0x0C,
    kCmdExtended = 0x1E,
    kCmdInput = 0x20,
    kCmdAudio = 0x60,
    kCmdFocus = 0xE0,  // only seen on the \\.\XboxGIP interface, not on the wire
};

const char* CommandName(uint8_t cmd) {
    switch (cmd) {
    case kCmdAck: return "ACK";
    case kCmdAnnounce: return "ANNOUNCE";
    case kCmdStatus: return "STATUS";
    case kCmdIdentify: return "IDENTIFY";
    case kCmdPower: return "POWER";
    case kCmdAuth: return "AUTH";
    case kCmdVirtualKey: return "VIRTUAL_KEY";
    case kCmdAudioCtrl: return "AUDIO_CTRL";
    case kCmdRumble: return "RUMBLE";
    case kCmdLed: return "LED";
    case kCmdHidReport: return "HID_REPORT";
    case kCmdFirmware: return "FIRMWARE";
    case kCmdExtended: return "EXTENDED";
    case kCmdInput: return "INPUT";
    case kCmdAudio: return "AUDIO";
    case kCmdFocus: return "FOCUS";
    default: return "?";
    }
}

struct GipHeader {
    uint64_t deviceId;
    uint8_t command;
    uint8_t options;   // low nibble: client id; 0x10 ack, 0x20 internal, 0x40 chunk start, 0x80 chunk
    uint8_t sequence;
    uint8_t unknown1;
    uint32_t length;   // payload bytes after the 20-byte header
    uint32_t unknown2;
};

// ---------------------------------------------------------------------------
// Small helpers
// ---------------------------------------------------------------------------

uint16_t Rd16(const uint8_t* p) { return uint16_t(p[0] | (p[1] << 8)); }
int16_t RdS16(const uint8_t* p) { return int16_t(Rd16(p)); }
uint32_t Rd32(const uint8_t* p) {
    return uint32_t(p[0]) | (uint32_t(p[1]) << 8) | (uint32_t(p[2]) << 16) | (uint32_t(p[3]) << 24);
}
uint64_t Rd64(const uint8_t* p) { return uint64_t(Rd32(p)) | (uint64_t(Rd32(p + 4)) << 32); }

std::string Fmt(const char* fmt, ...) {
    char buf[1024];
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(buf, sizeof buf, fmt, ap);
    va_end(ap);
    if (n < 0) return {};
    if (size_t(n) < sizeof buf) return std::string(buf, size_t(n));
    std::string s(size_t(n) + 1, '\0');
    va_start(ap, fmt);
    vsnprintf(s.data(), s.size(), fmt, ap);
    va_end(ap);
    s.resize(size_t(n));
    return s;
}

std::string Hex(const uint8_t* p, size_t n) {
    std::string s;
    s.reserve(n * 3);
    for (size_t i = 0; i < n; ++i) {
        if (i) s += ' ';
        s += Fmt("%02x", p[i]);
    }
    return s;
}

std::wstring Widen(const std::string& s) {
    if (s.empty()) return {};
    int n = MultiByteToWideChar(CP_UTF8, 0, s.data(), int(s.size()), nullptr, 0);
    std::wstring w(size_t(n), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.data(), int(s.size()), w.data(), n);
    return w;
}

std::string Narrow(const std::wstring& w) {
    if (w.empty()) return {};
    int n = WideCharToMultiByte(CP_UTF8, 0, w.data(), int(w.size()), nullptr, 0, nullptr, nullptr);
    std::string s(size_t(n), '\0');
    WideCharToMultiByte(CP_UTF8, 0, w.data(), int(w.size()), s.data(), n, nullptr, nullptr);
    return s;
}

std::string Timestamp() {
    SYSTEMTIME t;
    GetLocalTime(&t);
    return Fmt("%02u:%02u:%02u.%03u", t.wHour, t.wMinute, t.wSecond, t.wMilliseconds);
}

// ---------------------------------------------------------------------------
// Shared state between the reader thread and the UI
// ---------------------------------------------------------------------------

struct DeviceState {
    uint64_t id = 0;
    uint16_t vid = 0, pid = 0;
    std::string fw, hw, className;
    int batteryLevel = -1, batteryType = -1;
    bool connected = true;
    bool haveInput = false;
    uint16_t buttons = 0, lt = 0, rt = 0;
    int16_t lx = 0, ly = 0, rx = 0, ry = 0;
    uint64_t inputCount = 0, messageCount = 0;
    std::string lastSeen;
};

struct Line {
    bool input;
    std::string text;
};

struct Shared {
    std::mutex mu;
    std::vector<DeviceState> devices;  // in the order first seen
    std::deque<Line> pending;          // lines waiting for the UI list
    std::string ifaceStatus = "starting";
    int focus = -1;                    // last FOCUS message: 0 unfocused, 1 focused
    uint64_t totalMessages = 0;
    bool dirty = true;
} g;

std::atomic<bool> g_showInputInList{false};
HANDLE g_stopEvent = nullptr;

std::mutex g_logMu;
FILE* g_log = nullptr;
std::wstring g_logPath;

void LogWrite(const std::string& s) {
    std::lock_guard<std::mutex> lock(g_logMu);
    if (!g_log) return;
    fputs(s.c_str(), g_log);
    fputc('\n', g_log);
    fflush(g_log);
}

// Must be called with g.mu held.
void PushLine(bool input, std::string text) {
    if (input && !g_showInputInList.load()) return;
    g.pending.push_back({input, std::move(text)});
    while (g.pending.size() > 10000) g.pending.pop_front();
}

// Must be called with g.mu held.
void SetStatus(const std::string& status) {
    if (g.ifaceStatus == status) return;
    g.ifaceStatus = status;
    g.dirty = true;
    std::string line = Timestamp() + "  # " + status;
    PushLine(false, line);
    LogWrite(line);
}

// Must be called with g.mu held.
DeviceState& FindOrAddDevice(uint64_t id) {
    for (auto& d : g.devices)
        if (d.id == id) return d;
    g.devices.push_back({});
    g.devices.back().id = id;
    return g.devices.back();
}

// ---------------------------------------------------------------------------
// Decoders. Each returns a one-line summary plus optional detail lines and may
// update the device's live state.
// ---------------------------------------------------------------------------

struct Decoded {
    std::string summary;
    std::vector<std::string> details;
};

std::string VersionString(const uint8_t* p) {
    return Fmt("%u.%u.%u.%u", Rd16(p), Rd16(p + 2), Rd16(p + 4), Rd16(p + 6));
}

Decoded DecodeAnnounce(const uint8_t* p, size_t n, DeviceState& dev) {
    Decoded r;
    if (n < 12) {
        r.summary = "announce too short";
        return r;
    }
    dev.vid = Rd16(p + 8);
    dev.pid = Rd16(p + 10);
    r.summary = Fmt("addr %02x:%02x:%02x:%02x:%02x:%02x  %04X:%04X", p[0], p[1], p[2], p[3], p[4], p[5],
                    dev.vid, dev.pid);
    if (n >= 20) {
        dev.fw = VersionString(p + 12);
        r.summary += "  fw " + dev.fw;
    }
    if (n >= 28) {
        dev.hw = VersionString(p + 20);
        r.summary += "  hw " + dev.hw;
    }
    return r;
}

const char* BatteryLevelName(int level) {
    static const char* names[] = {"Low", "Medium", "High", "Full"};
    return level >= 0 && level < 4 ? names[level] : "?";
}

const char* BatteryTypeName(int type) {
    static const char* names[] = {"none/wired", "AA batteries", "charge kit", "type 3"};
    return type >= 0 && type < 4 ? names[type] : "?";
}

Decoded DecodeStatus(const uint8_t* p, size_t n, DeviceState& dev) {
    Decoded r;
    if (n < 1) {
        r.summary = "status too short";
        return r;
    }
    dev.batteryLevel = p[0] & 0x03;
    dev.batteryType = (p[0] >> 2) & 0x03;
    dev.connected = (p[0] & 0x80) != 0;
    r.summary = Fmt("battery %s, %s, %s", BatteryLevelName(dev.batteryLevel), BatteryTypeName(dev.batteryType),
                    dev.connected ? "connected" : "DISCONNECTED");
    return r;
}

const char* kButtonNames[16] = {"Sync", "bit1", "Menu", "View", "A",  "B",  "X",  "Y",
                                "DUp",  "DDown", "DLeft", "DRight", "LB", "RB", "LS", "RS"};

std::string ButtonList(uint16_t buttons) {
    std::string s;
    for (int i = 0; i < 16; ++i) {
        if (buttons & (1u << i)) {
            if (!s.empty()) s += ' ';
            s += kButtonNames[i];
        }
    }
    return s.empty() ? "-" : s;
}

Decoded DecodeInput(const uint8_t* p, size_t n, DeviceState& dev) {
    Decoded r;
    if (n < 14) {
        r.summary = "input too short";
        return r;
    }
    dev.haveInput = true;
    dev.inputCount++;
    dev.buttons = Rd16(p);
    dev.lt = Rd16(p + 2);
    dev.rt = Rd16(p + 4);
    dev.lx = RdS16(p + 6);
    dev.ly = RdS16(p + 8);
    dev.rx = RdS16(p + 10);
    dev.ry = RdS16(p + 12);
    r.summary = Fmt("LT %4u RT %4u  LS(%+6d,%+6d) RS(%+6d,%+6d)  %s", dev.lt, dev.rt, dev.lx, dev.ly, dev.rx,
                    dev.ry, ButtonList(dev.buttons).c_str());
    if (n > 14) r.summary += Fmt("  (+%zu extra bytes)", n - 14);
    return r;
}

Decoded DecodeVirtualKey(const uint8_t* p, size_t n) {
    Decoded r;
    if (n < 2) {
        r.summary = "virtual key too short";
        return r;
    }
    r.summary = Fmt("key 0x%02x%s %s", p[1], p[1] == 0x5B ? " (Guide)" : "", p[0] ? "down" : "up");
    return r;
}

Decoded DecodePower(const uint8_t* p, size_t n) {
    Decoded r;
    if (n < 1) {
        r.summary = "power too short";
        return r;
    }
    const char* name = p[0] == 0 ? "on" : p[0] == 1 ? "sleep" : p[0] == 4 ? "off" : p[0] == 7 ? "reset" : "?";
    r.summary = Fmt("mode %u (%s)", p[0], name);
    return r;
}

Decoded DecodeLed(const uint8_t* p, size_t n) {
    Decoded r;
    if (n < 3) {
        r.summary = "LED too short";
        return r;
    }
    r.summary = Fmt("sub %u mode %u brightness %u", p[0], p[1], p[2]);
    return r;
}

Decoded DecodeFocus(const uint8_t* p, size_t n) {
    Decoded r;
    if (n < 1) {
        r.summary = "focus too short";
        return r;
    }
    g.focus = p[0] ? 1 : 0;
    r.summary = p[0] ? "this app is focused (input reports enabled)" : "this app lost focus (input reports paused)";
    return r;
}

// --- IDENTIFY (device descriptor) ---

// Parses the class-name block: count, then (u16 length, ASCII bytes) per name.
bool ParseClasses(const uint8_t* d, size_t n, size_t off, std::vector<std::string>* out) {
    if (off == 0 || off >= n) return false;
    unsigned count = d[off++];
    if (count == 0 || count > 32) return false;
    for (unsigned i = 0; i < count; ++i) {
        if (off + 2 > n) return false;
        size_t len = Rd16(d + off);
        off += 2;
        if (len == 0 || len > 256 || off + len > n) return false;
        for (size_t k = 0; k < len; ++k)
            if (d[off + k] < 0x20 || d[off + k] > 0x7E) return false;
        if (out) out->emplace_back(reinterpret_cast<const char*>(d + off), len);
        off += len;
    }
    return true;
}

// Returns a pointer to a block's elements and sets count, or nullptr.
const uint8_t* Block(const uint8_t* d, size_t n, uint16_t off, size_t itemLen, unsigned* count) {
    if (off == 0 || size_t(off) + 1 > n) return nullptr;
    *count = d[off];
    if (size_t(off) + 1 + size_t(*count) * itemLen > n) return nullptr;
    return d + off + 1;
}

std::string GuidString(const uint8_t* g16) {
    return Fmt("%08X-%04X-%04X-%02X%02X-%02X%02X%02X%02X%02X%02X", Rd32(g16), Rd16(g16 + 4), Rd16(g16 + 6),
               g16[8], g16[9], g16[10], g16[11], g16[12], g16[13], g16[14], g16[15]);
}

const char* GuidName(const std::string& guid) {
    struct Known {
        const char* guid;
        const char* name;
    };
    // Names from SDL's SDL_hidapi_gip.c.
    static const Known known[] = {
        {"B8F31FE7-7386-40E9-A9F8-2F21263ACFB7", "NavigationController"},
        {"082E402C-07DF-45E1-A5AB-A3127AF197B5", "IGamepad"},
        {"9776FF56-9BFD-4581-AD45-B645BBA526D6", "IController"},
        {"332054CC-A34B-41D5-A34A-A6A6711EC4B3", "ArcadeStick"},
        {"03F1A011-EFE9-4CC1-969C-38DC55F404D0", "FlightStick"},
        {"646979CF-6B71-4E96-8DF9-59E398D7420C", "Wheel"},
        {"87F2E56B-C3BB-49B1-8265-FFFFF37799EE", "DynamicLatencyInput"},
        {"BC25D1A3-C24E-4992-9DDA-EF4F123EF5DC", "IHeadset"},
        {"ECDDD2FE-D387-4294-BD96-1A712E3DC77D", "IConsoleFunctionMap_InputReport"},
        {"137D4BD0-9347-4472-AA26-8C34A08FF9BD", "IConsoleFunctionMap_OverflowInputReport"},
        {"7A34CE77-7DE2-45C6-8CA4-0042C08BD94A", "IDevAuthPCOptOut"},
        {"37D19FF7-B5C6-49D1-A75E-03B24BEF8C89", "IEliteButtons"},
    };
    for (const auto& k : known)
        if (guid == k.guid) return k.name;
    return nullptr;
}

std::string ByteList(const uint8_t* e, unsigned count) {
    if (count == 0) return " (none)";
    std::string s;
    for (unsigned i = 0; i < count; ++i) s += Fmt(" %02x", e[i]);
    return s;
}

Decoded DecodeIdentify(const uint8_t* p, size_t n, DeviceState& dev) {
    Decoded r;
    if (n < 36) {
        r.summary = "descriptor too short";
        return r;
    }
    uint16_t vid = Rd16(p), pid = Rd16(p + 2);
    if (vid) dev.vid = vid;
    if (pid) dev.pid = pid;
    r.summary = Fmt("descriptor %04X:%04X, %zu bytes", vid, pid, n);

    // The offset table sits at payload+20 (VID/PID, then xone's 16 unknown
    // bytes). Sources disagree on what the offsets are relative to, so try each
    // candidate base and keep the first one whose class-name block parses.
    uint16_t offs[8];
    for (int i = 0; i < 8; ++i) offs[i] = Rd16(p + 20 + 2 * i);
    static const size_t kBases[] = {4, 20, 0};
    size_t base = SIZE_MAX;
    for (size_t b : kBases) {
        if (b < n && ParseClasses(p + b, n - b, offs[5], nullptr)) {
            base = b;
            break;
        }
    }
    r.details.push_back(Fmt("offsets: cmds %u fw %u audio %u caps_out %u caps_in %u classes %u ifaces %u hid %u",
                            offs[0], offs[1], offs[2], offs[3], offs[4], offs[5], offs[6], offs[7]));
    if (base == SIZE_MAX) {
        r.summary += ", block offsets not understood (see hex)";
        return r;
    }
    r.details.push_back(Fmt("offsets are relative to payload+%zu", base));
    const uint8_t* d = p + base;
    size_t dn = n - base;

    std::vector<std::string> classes;
    ParseClasses(d, dn, offs[5], &classes);
    std::string classList;
    for (const auto& c : classes) classList += (classList.empty() ? "" : ", ") + c;
    r.details.push_back("classes: " + classList);
    if (!classes.empty()) {
        dev.className = classes[0];
        r.summary += ", " + classes[0];
    }

    unsigned count = 0;
    if (const uint8_t* e = Block(d, dn, offs[0], 23, &count)) {
        // Direction bits as observed on a 1697 pad: input report 0x20 carries
        // 0x10 and rumble 0x09 carries 0x08.
        std::string s = Fmt("device-defined commands (%u):", count);
        for (unsigned i = 0; i < count; ++i) {
            const uint8_t* c = e + 23 * i;
            const char* dir = (c[7] & 0x10) ? " from-device" : (c[7] & 0x08) ? " to-device" : "";
            s += Fmt(" [0x%02x maxlen %u opt 0x%02x%s]", c[2], Rd16(c + 3), c[7], dir);
        }
        r.details.push_back(s);
    }
    if (const uint8_t* e = Block(d, dn, offs[1], 4, &count)) {
        std::string s = "supported firmware versions:";
        for (unsigned i = 0; i < count; ++i) s += Fmt(" %u.%u", Rd16(e + 4 * i), Rd16(e + 4 * i + 2));
        r.details.push_back(s);
    }
    if (const uint8_t* e = Block(d, dn, offs[2], 2, &count))
        r.details.push_back("audio formats:" + ByteList(e, count * 2));
    if (const uint8_t* e = Block(d, dn, offs[3], 1, &count))
        r.details.push_back("capabilities_out:" + ByteList(e, count));
    if (const uint8_t* e = Block(d, dn, offs[4], 1, &count))
        r.details.push_back("capabilities_in:" + ByteList(e, count));
    if (const uint8_t* e = Block(d, dn, offs[6], 16, &count)) {
        for (unsigned i = 0; i < count; ++i) {
            std::string guid = GuidString(e + 16 * i);
            const char* name = GuidName(guid);
            r.details.push_back("interface {" + guid + "}" + (name ? std::string(" ") + name : std::string()));
        }
    }
    if (const uint8_t* e = Block(d, dn, offs[7], 1, &count))
        r.details.push_back(Fmt("HID descriptor (%u bytes):", count) + ByteList(e, count));
    return r;
}

// ---------------------------------------------------------------------------
// Message handling (reader thread)
// ---------------------------------------------------------------------------

std::string OptionFlags(uint8_t opt) {
    std::string s;
    if (opt & 0x10) s += "A";
    if (opt & 0x20) s += "I";
    if (opt & 0x40) s += "S";
    if (opt & 0x80) s += "C";
    return s.empty() ? "-" : s;
}

void ProcessMessage(const GipHeader& h, const uint8_t* payload, size_t len) {
    std::string base = Fmt("%s  dev %016llX  %-11s 0x%02X  opt %02X %-4s c%u  seq %3u  len %4zu",
                           Timestamp().c_str(), static_cast<unsigned long long>(h.deviceId), CommandName(h.command),
                           h.command, h.options, OptionFlags(h.options).c_str(), h.options & 0x0F, h.sequence, len);
    if (h.unknown1 || h.unknown2) base += Fmt("  u1 %02X u2 %08X", h.unknown1, h.unknown2);

    Decoded dec;
    bool isInput = h.command == kCmdInput;
    {
        std::lock_guard<std::mutex> lock(g.mu);
        g.totalMessages++;
        g.dirty = true;
        DeviceState* dev = nullptr;
        if (h.command != kCmdFocus) {
            dev = &FindOrAddDevice(h.deviceId);
            dev->messageCount++;
            dev->lastSeen = Timestamp();
        }
        switch (h.command) {
        case kCmdAnnounce: dec = DecodeAnnounce(payload, len, *dev); break;
        case kCmdStatus: dec = DecodeStatus(payload, len, *dev); break;
        case kCmdIdentify: dec = DecodeIdentify(payload, len, *dev); break;
        case kCmdPower: dec = DecodePower(payload, len); break;
        case kCmdVirtualKey: dec = DecodeVirtualKey(payload, len); break;
        case kCmdLed: dec = DecodeLed(payload, len); break;
        case kCmdInput: dec = DecodeInput(payload, len, *dev); break;
        case kCmdFocus: dec = DecodeFocus(payload, len); break;
        default: break;
        }

        std::string listLine = base;
        if (!dec.summary.empty()) listLine += "  | " + dec.summary;
        if (!isInput && len) {
            size_t shown = len < 24 ? len : 24;
            listLine += "  | " + Hex(payload, shown) + (len > shown ? " ..." : "");
        }
        PushLine(isInput, listLine);
        for (const auto& detail : dec.details) PushLine(isInput, "        " + detail);
    }

    // Full record for the log file: header line, decoded details, complete hex.
    std::string fileLine = base;
    if (!dec.summary.empty()) fileLine += "  | " + dec.summary;
    if (len && len <= 48) {
        fileLine += "  | " + Hex(payload, len);
        LogWrite(fileLine);
    } else {
        LogWrite(fileLine);
        for (size_t off = 0; off < len; off += 32) {
            size_t chunk = len - off < 32 ? len - off : 32;
            LogWrite(Fmt("        %04zx: ", off) + Hex(payload + off, chunk));
        }
    }
    for (const auto& detail : dec.details) LogWrite("        " + detail);
}

// One ReadFile may in principle carry more than one message; walk them all.
void ProcessBuffer(const uint8_t* buf, size_t n) {
    size_t off = 0;
    while (off < n) {
        if (n - off < kHeaderSize) {
            std::string line = Timestamp() + Fmt("  # %zu trailing bytes: ", n - off) + Hex(buf + off, n - off);
            LogWrite(line);
            return;
        }
        const uint8_t* p = buf + off;
        GipHeader h;
        h.deviceId = Rd64(p);
        h.command = p[8];
        h.options = p[9];
        h.sequence = p[10];
        h.unknown1 = p[11];
        h.length = Rd32(p + 12);
        h.unknown2 = Rd32(p + 16);
        size_t avail = n - off - kHeaderSize;
        if (h.length > avail) {
            LogWrite(Timestamp() + Fmt("  # header says %u payload bytes but only %zu were read", h.length, avail));
            ProcessMessage(h, p + kHeaderSize, avail);
            return;
        }
        ProcessMessage(h, p + kHeaderSize, h.length);
        off += kHeaderSize + h.length;
    }
}

// Waits on an overlapped operation; returns false on stop or timeout.
bool WaitOverlapped(HANDLE file, OVERLAPPED* ov, DWORD timeoutMs, DWORD* bytes, DWORD* error) {
    HANDLE waits[2] = {g_stopEvent, ov->hEvent};
    DWORD w = WaitForMultipleObjects(2, waits, FALSE, timeoutMs);
    if (w != WAIT_OBJECT_0 + 1) {
        CancelIoEx(file, ov);
        GetOverlappedResult(file, ov, bytes, TRUE);
        *error = w == WAIT_TIMEOUT ? ERROR_TIMEOUT : ERROR_CANCELLED;
        return false;
    }
    if (!GetOverlappedResult(file, ov, bytes, FALSE)) {
        *error = GetLastError();
        return false;
    }
    *error = ERROR_SUCCESS;
    return true;
}

bool Stopping() { return WaitForSingleObject(g_stopEvent, 0) == WAIT_OBJECT_0; }

void ReaderThread() {
    std::vector<uint8_t> buf(64 * 1024);
    while (!Stopping()) {
        HANDLE file = CreateFileW(kGipPath, GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr,
                                  OPEN_EXISTING, FILE_FLAG_OVERLAPPED, nullptr);
        if (file == INVALID_HANDLE_VALUE) {
            DWORD err = GetLastError();
            {
                std::lock_guard<std::mutex> lock(g.mu);
                SetStatus(Fmt("waiting: cannot open \\\\.\\XboxGIP (error %lu%s), retrying every second", err,
                              err == ERROR_FILE_NOT_FOUND ? ", usually means no Xbox controller is connected" : ""));
            }
            WaitForSingleObject(g_stopEvent, 1000);
            continue;
        }
        {
            std::lock_guard<std::mutex> lock(g.mu);
            SetStatus("open");
        }

        OVERLAPPED readOv = {};
        readOv.hEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        OVERLAPPED ioctlOv = {};
        ioctlOv.hEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);

        // Ask for re-enumeration first, then start reading; this is the order
        // xbledctl uses and the one that gets replayed arrival messages.
        {
            BOOL ok = DeviceIoControl(file, kIoctlReenumerate, nullptr, 0, nullptr, 0, nullptr, &ioctlOv);
            DWORD ioErr = ok ? ERROR_SUCCESS : GetLastError();
            if (!ok && ioErr == ERROR_IO_PENDING) {
                DWORD ignored = 0;
                WaitOverlapped(file, &ioctlOv, 3000, &ignored, &ioErr);
            }
            LogWrite(Timestamp() + (ioErr == ERROR_SUCCESS ? "  # re-enumerate request accepted"
                                                           : Fmt("  # re-enumerate request failed: error %lu", ioErr)));
        }

        bool readPending = false;
        DWORD bytes = 0, err = 0;
        if (ReadFile(file, buf.data(), DWORD(buf.size()), nullptr, &readOv) || GetLastError() == ERROR_IO_PENDING)
            readPending = true;
        else
            err = GetLastError();

        while (readPending) {
            if (!WaitOverlapped(file, &readOv, INFINITE, &bytes, &err)) {
                readPending = false;
                if (err == ERROR_MORE_DATA) {
                    LogWrite(Timestamp() + "  # message larger than the 64 KB read buffer was dropped");
                } else {
                    break;
                }
            } else if (bytes == 0) {
                LogWrite(Timestamp() + "  # read completed with 0 bytes");
            } else {
                ProcessBuffer(buf.data(), bytes);
            }
            ResetEvent(readOv.hEvent);
            if (ReadFile(file, buf.data(), DWORD(buf.size()), nullptr, &readOv) || GetLastError() == ERROR_IO_PENDING) {
                readPending = true;
            } else {
                err = GetLastError();
                readPending = false;
            }
        }

        CloseHandle(readOv.hEvent);
        CloseHandle(ioctlOv.hEvent);
        CloseHandle(file);
        if (Stopping()) break;
        {
            std::lock_guard<std::mutex> lock(g.mu);
            SetStatus(Fmt("read failed (error %lu), reopening", err));
        }
        WaitForSingleObject(g_stopEvent, 1000);
    }
}

// ---------------------------------------------------------------------------
// UI
// ---------------------------------------------------------------------------

enum : int { kIdShowInput = 101, kIdPause, kIdClear, kIdOpenLog, kIdList };
constexpr UINT_PTR kTimerRefresh = 1;
constexpr UINT_PTR kTimerExit = 2;
constexpr int kHeaderLines = 3;
constexpr int kDeviceLines = 5;  // 4 text lines + spacing
constexpr int kMaxListLines = 5000;

struct Ui {
    HWND hwnd = nullptr, chkInput = nullptr, btnPause = nullptr, btnClear = nullptr, btnOpen = nullptr,
         list = nullptr;
    HFONT uiFont = nullptr, monoFont = nullptr;
    HPEN gridPen = nullptr;
    int dpi = 96;
    int lineH = 16, pad = 8, rowH = 26;
    int panelH = 0;
    size_t shownDevices = 0;
    bool paused = false;
} ui;

int Scale(int v) { return MulDiv(v, ui.dpi, 96); }

struct Snapshot {
    std::vector<DeviceState> devices;
    std::string status;
    int focus;
    uint64_t total;
};

Snapshot TakeSnapshot() {
    std::lock_guard<std::mutex> lock(g.mu);
    g.dirty = false;
    return {g.devices, g.ifaceStatus, g.focus, g.totalMessages};
}

int PanelHeight(size_t devices) {
    size_t blocks = devices ? devices : 1;
    return ui.pad * 2 + kHeaderLines * ui.lineH + ui.lineH / 2 + int(blocks) * kDeviceLines * ui.lineH;
}

void Layout() {
    RECT rc;
    GetClientRect(ui.hwnd, &rc);
    ui.panelH = PanelHeight(ui.shownDevices);
    int y = ui.panelH + ui.pad;
    int x = ui.pad;
    MoveWindow(ui.chkInput, x, y, Scale(200), ui.rowH, TRUE);
    x += Scale(208);
    MoveWindow(ui.btnPause, x, y, Scale(100), ui.rowH, TRUE);
    x += Scale(108);
    MoveWindow(ui.btnClear, x, y, Scale(100), ui.rowH, TRUE);
    x += Scale(108);
    MoveWindow(ui.btnOpen, x, y, Scale(130), ui.rowH, TRUE);
    int listTop = y + ui.rowH + ui.pad;
    MoveWindow(ui.list, ui.pad, listTop, rc.right - 2 * ui.pad, std::max(0, int(rc.bottom) - listTop - ui.pad), TRUE);
    InvalidateRect(ui.hwnd, nullptr, TRUE);
}

void DrawText8(HDC dc, int x, int y, const std::string& s) {
    std::wstring w = Widen(s);
    TextOutW(dc, x, y, w.c_str(), int(w.size()));
}

void DrawVisuals(HDC dc, int x, int y, const DeviceState& d) {
    int box = 4 * ui.lineH, bar = ui.lineH, gap = ui.lineH / 2, dot = Scale(4);
    HBRUSH frameBrush = GetSysColorBrush(COLOR_GRAYTEXT);
    HBRUSH fillBrush = GetSysColorBrush(COLOR_HIGHLIGHT);

    auto trigger = [&](int tx, uint16_t value) {
        RECT r = {tx, y, tx + bar, y + box};
        FrameRect(dc, &r, frameBrush);
        int h = int((box - 2) * (value > 1023 ? 1023 : value) / 1023);
        RECT f = {r.left + 1, r.bottom - 1 - h, r.right - 1, r.bottom - 1};
        FillRect(dc, &f, fillBrush);
    };
    auto stick = [&](int sx, int16_t vx, int16_t vy, bool clicked) {
        RECT r = {sx, y, sx + box, y + box};
        if (clicked) FillRect(dc, &r, GetSysColorBrush(COLOR_3DLIGHT));
        FrameRect(dc, &r, frameBrush);
        int cx = (r.left + r.right) / 2, cy = (r.top + r.bottom) / 2;
        HGDIOBJ oldPen = SelectObject(dc, ui.gridPen);
        MoveToEx(dc, r.left + 1, cy, nullptr);
        LineTo(dc, r.right - 1, cy);
        MoveToEx(dc, cx, r.top + 1, nullptr);
        LineTo(dc, cx, r.bottom - 1);
        SelectObject(dc, oldPen);
        int half = box / 2 - dot - 1;
        int px = cx + int(double(vx) / 32768.0 * half);
        int py = cy - int(double(vy) / 32768.0 * half);
        HGDIOBJ oldBrush = SelectObject(dc, fillBrush);
        HGDIOBJ oldPen2 = SelectObject(dc, GetStockObject(NULL_PEN));
        Ellipse(dc, px - dot, py - dot, px + dot + 1, py + dot + 1);
        SelectObject(dc, oldPen2);
        SelectObject(dc, oldBrush);
    };

    trigger(x, d.lt);
    x += bar + gap;
    stick(x, d.lx, d.ly, (d.buttons & 0x4000) != 0);
    x += box + gap;
    stick(x, d.rx, d.ry, (d.buttons & 0x8000) != 0);
    x += box + gap;
    trigger(x, d.rt);
}

int VisualsWidth() { return 2 * ui.lineH + 2 * 4 * ui.lineH + 3 * (ui.lineH / 2); }

void PaintPanel(HDC dc, const RECT& rc, const Snapshot& s) {
    FillRect(dc, &rc, GetSysColorBrush(COLOR_WINDOW));
    SetBkMode(dc, TRANSPARENT);
    SetTextColor(dc, GetSysColor(COLOR_WINDOWTEXT));
    HGDIOBJ oldFont = SelectObject(dc, ui.monoFont);

    int x = ui.pad, y = ui.pad;
    const char* focus = s.focus == 1 ? "focused" : s.focus == 0 ? "not focused" : "unknown";
    DrawText8(dc, x, y,
              Fmt("\\\\.\\XboxGIP: %s    messages: %llu    driver says this window is: %s", s.status.c_str(),
                  static_cast<unsigned long long>(s.total), focus));
    y += ui.lineH;
    DrawText8(dc, x, y, "log: " + Narrow(g_logPath));
    y += ui.lineH;
    SetTextColor(dc, GetSysColor(COLOR_GRAYTEXT));
    DrawText8(dc, x, y, "Read-only. Input reports only arrive while this window has focus; everything is also logged.");
    SetTextColor(dc, GetSysColor(COLOR_WINDOWTEXT));
    y += ui.lineH + ui.lineH / 2;

    if (s.devices.empty()) DrawText8(dc, x, y, "No GIP devices seen yet.");
    bool roomForVisuals = rc.right - rc.left > Scale(640) + VisualsWidth();
    for (size_t i = 0; i < s.devices.size(); ++i) {
        const DeviceState& d = s.devices[i];
        int top = y;
        DrawText8(dc, x, y,
                  Fmt("[%zu] dev %016llX   %04X:%04X   fw %s   hw %s", i + 1, static_cast<unsigned long long>(d.id),
                      d.vid, d.pid, d.fw.empty() ? "?" : d.fw.c_str(), d.hw.empty() ? "?" : d.hw.c_str()));
        y += ui.lineH;
        std::string battery = d.batteryLevel < 0 ? "?"
                                                 : Fmt("%s (%s)", BatteryLevelName(d.batteryLevel),
                                                       BatteryTypeName(d.batteryType));
        DrawText8(dc, x, y,
                  Fmt("    %s   battery %s   %s   last msg %s", d.className.empty() ? "class ?" : d.className.c_str(),
                      battery.c_str(), d.connected ? "connected" : "DISCONNECTED", d.lastSeen.c_str()));
        y += ui.lineH;
        if (d.haveInput) {
            DrawText8(dc, x, y, "    buttons: " + ButtonList(d.buttons));
            y += ui.lineH;
            DrawText8(dc, x, y,
                      Fmt("    LT %4u  RT %4u  LS(%+6d,%+6d)  RS(%+6d,%+6d)  reports %llu", d.lt, d.rt, d.lx, d.ly,
                          d.rx, d.ry, static_cast<unsigned long long>(d.inputCount)));
        } else {
            SetTextColor(dc, GetSysColor(COLOR_GRAYTEXT));
            DrawText8(dc, x, y, "    no input reports yet (click this window, then use the controller)");
            SetTextColor(dc, GetSysColor(COLOR_WINDOWTEXT));
        }
        if (roomForVisuals) DrawVisuals(dc, rc.right - ui.pad - VisualsWidth(), top, d);
        y = top + kDeviceLines * ui.lineH;
    }
    SelectObject(dc, oldFont);
}

void DrainPendingLines() {
    std::deque<Line> lines;
    {
        std::lock_guard<std::mutex> lock(g.mu);
        lines.swap(g.pending);
    }
    if (ui.paused || lines.empty()) return;
    bool showInput = g_showInputInList.load();
    SendMessageW(ui.list, WM_SETREDRAW, FALSE, 0);
    for (const auto& line : lines) {
        if (line.input && !showInput) continue;
        std::wstring w = Widen(line.text);
        SendMessageW(ui.list, LB_ADDSTRING, 0, reinterpret_cast<LPARAM>(w.c_str()));
    }
    LRESULT count = SendMessageW(ui.list, LB_GETCOUNT, 0, 0);
    while (count > kMaxListLines) {
        SendMessageW(ui.list, LB_DELETESTRING, 0, 0);
        --count;
    }
    if (count > 0) SendMessageW(ui.list, LB_SETTOPINDEX, WPARAM(count - 1), 0);
    SendMessageW(ui.list, WM_SETREDRAW, TRUE, 0);
    InvalidateRect(ui.list, nullptr, TRUE);
}

void OnTimer() {
    DrainPendingLines();
    bool dirty;
    size_t deviceCount;
    {
        std::lock_guard<std::mutex> lock(g.mu);
        dirty = g.dirty;
        deviceCount = g.devices.size();
    }
    if (!dirty) return;
    if (deviceCount != ui.shownDevices) {
        ui.shownDevices = deviceCount;
        Layout();
        return;
    }
    RECT rc;
    GetClientRect(ui.hwnd, &rc);
    rc.bottom = ui.panelH;
    InvalidateRect(ui.hwnd, &rc, FALSE);
}

void OnPaint(HWND hwnd) {
    PAINTSTRUCT ps;
    HDC dc = BeginPaint(hwnd, &ps);
    RECT client;
    GetClientRect(hwnd, &client);
    RECT panel = {0, 0, client.right, ui.panelH};
    if (panel.right > 0 && panel.bottom > 0) {
        HDC mem = CreateCompatibleDC(dc);
        HBITMAP bmp = CreateCompatibleBitmap(dc, panel.right, panel.bottom);
        HGDIOBJ old = SelectObject(mem, bmp);
        PaintPanel(mem, panel, TakeSnapshot());
        BitBlt(dc, 0, 0, panel.right, panel.bottom, mem, 0, 0, SRCCOPY);
        SelectObject(mem, old);
        DeleteObject(bmp);
        DeleteDC(mem);
    }
    EndPaint(hwnd, &ps);
}

void OpenLogFolder() {
    std::wstring args = L"/select,\"" + g_logPath + L"\"";
    ShellExecuteW(nullptr, L"open", L"explorer.exe", args.c_str(), nullptr, SW_SHOWNORMAL);
}

HWND MakeButton(HWND parent, const wchar_t* text, int id, DWORD style) {
    HWND h = CreateWindowExW(0, L"BUTTON", text, WS_CHILD | WS_VISIBLE | WS_TABSTOP | style, 0, 0, 10, 10, parent,
                             reinterpret_cast<HMENU>(static_cast<INT_PTR>(id)), GetModuleHandleW(nullptr), nullptr);
    SendMessageW(h, WM_SETFONT, reinterpret_cast<WPARAM>(ui.uiFont), TRUE);
    return h;
}

LRESULT CALLBACK WndProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    switch (msg) {
    case WM_CREATE: {
        ui.hwnd = hwnd;
        ui.chkInput = MakeButton(hwnd, L"Show input reports in list", kIdShowInput, BS_AUTOCHECKBOX);
        ui.btnPause = MakeButton(hwnd, L"Pause list", kIdPause, BS_PUSHBUTTON);
        ui.btnClear = MakeButton(hwnd, L"Clear list", kIdClear, BS_PUSHBUTTON);
        ui.btnOpen = MakeButton(hwnd, L"Show log file", kIdOpenLog, BS_PUSHBUTTON);
        ui.list = CreateWindowExW(WS_EX_CLIENTEDGE, L"LISTBOX", nullptr,
                                  WS_CHILD | WS_VISIBLE | WS_VSCROLL | WS_HSCROLL | LBS_NOINTEGRALHEIGHT |
                                      LBS_EXTENDEDSEL,
                                  0, 0, 10, 10, hwnd, reinterpret_cast<HMENU>(static_cast<INT_PTR>(kIdList)),
                                  GetModuleHandleW(nullptr), nullptr);
        SendMessageW(ui.list, WM_SETFONT, reinterpret_cast<WPARAM>(ui.monoFont), TRUE);
        SendMessageW(ui.list, LB_SETHORIZONTALEXTENT, Scale(2400), 0);
        Layout();
        SetTimer(hwnd, kTimerRefresh, 33, nullptr);
        return 0;
    }
    case WM_SIZE:
        Layout();
        return 0;
    case WM_GETMINMAXINFO: {
        auto* mm = reinterpret_cast<MINMAXINFO*>(lp);
        mm->ptMinTrackSize.x = Scale(640);
        mm->ptMinTrackSize.y = Scale(420);
        return 0;
    }
    case WM_TIMER:
        if (wp == kTimerRefresh) OnTimer();
        if (wp == kTimerExit) DestroyWindow(hwnd);
        return 0;
    case WM_COMMAND:
        switch (LOWORD(wp)) {
        case kIdShowInput:
            g_showInputInList = SendMessageW(ui.chkInput, BM_GETCHECK, 0, 0) == BST_CHECKED;
            return 0;
        case kIdPause:
            ui.paused = !ui.paused;
            SetWindowTextW(ui.btnPause, ui.paused ? L"Resume list" : L"Pause list");
            return 0;
        case kIdClear:
            SendMessageW(ui.list, LB_RESETCONTENT, 0, 0);
            return 0;
        case kIdOpenLog:
            OpenLogFolder();
            return 0;
        }
        break;
    case WM_PAINT:
        OnPaint(hwnd);
        return 0;
    case WM_DESTROY:
        KillTimer(hwnd, kTimerRefresh);
        PostQuitMessage(0);
        return 0;
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}

std::wstring ExeDir() {
    wchar_t path[MAX_PATH];
    DWORD n = GetModuleFileNameW(nullptr, path, MAX_PATH);
    std::wstring s(path, n);
    size_t slash = s.find_last_of(L"\\/");
    return slash == std::wstring::npos ? L"." : s.substr(0, slash);
}

bool OpenLog(const std::wstring& dir) {
    CreateDirectoryW(dir.c_str(), nullptr);
    SYSTEMTIME t;
    GetLocalTime(&t);
    wchar_t name[64];
    swprintf_s(name, L"gip-%04u%02u%02u-%02u%02u%02u.log", t.wYear, t.wMonth, t.wDay, t.wHour, t.wMinute, t.wSecond);
    g_logPath = dir + L"\\" + name;
    if (_wfopen_s(&g_log, g_logPath.c_str(), L"w") != 0) {
        g_log = nullptr;
        return false;
    }
    LogWrite(Fmt("# gipmon log, started %04u-%02u-%02u %02u:%02u:%02u (read-only; nothing is written to the device)",
                 t.wYear, t.wMonth, t.wDay, t.wHour, t.wMinute, t.wSecond));
    LogWrite("# columns: time  dev <device id>  <command> 0x<id>  opt <options> <A=ack I=internal S=chunk-start "
             "C=chunk> c<client>  seq  len | decoded | payload hex");
    return true;
}

}  // namespace

int WINAPI wWinMain(HINSTANCE instance, HINSTANCE, PWSTR, int show) {
    SetProcessDPIAware();

    std::wstring logDir = ExeDir() + L"\\logs";
    int exitAfterSeconds = 0;
    int argc = 0;
    wchar_t** argv = CommandLineToArgvW(GetCommandLineW(), &argc);
    for (int i = 1; argv && i < argc; ++i) {
        std::wstring a = argv[i];
        if (a == L"--log-dir" && i + 1 < argc) {
            logDir = argv[++i];
        } else if (a == L"--exit-after" && i + 1 < argc) {
            exitAfterSeconds = _wtoi(argv[++i]);
        } else {
            MessageBoxW(nullptr,
                        L"Usage: gipmon.exe [--log-dir <folder>] [--exit-after <seconds>]\n\n"
                        L"Logs every message from \\\\.\\XboxGIP. Default log folder is 'logs' next to the exe.",
                        L"gipmon", MB_OK | MB_ICONINFORMATION);
            return 2;
        }
    }
    if (argv) LocalFree(argv);

    if (!OpenLog(logDir)) {
        MessageBoxW(nullptr, (L"Could not create log file in " + logDir).c_str(), L"gipmon", MB_OK | MB_ICONERROR);
        return 1;
    }

    HDC screen = GetDC(nullptr);
    ui.dpi = GetDeviceCaps(screen, LOGPIXELSY);
    ReleaseDC(nullptr, screen);
    ui.pad = Scale(8);
    ui.rowH = Scale(26);
    ui.uiFont = CreateFontW(-MulDiv(9, ui.dpi, 72), 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE, DEFAULT_CHARSET,
                            OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY, DEFAULT_PITCH, L"Segoe UI");
    ui.monoFont = CreateFontW(-MulDiv(9, ui.dpi, 72), 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE, DEFAULT_CHARSET,
                              OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY, FIXED_PITCH, L"Consolas");
    ui.gridPen = CreatePen(PS_SOLID, 1, GetSysColor(COLOR_3DLIGHT));
    {
        HDC dc = GetDC(nullptr);
        HGDIOBJ old = SelectObject(dc, ui.monoFont);
        TEXTMETRICW tm;
        GetTextMetricsW(dc, &tm);
        SelectObject(dc, old);
        ReleaseDC(nullptr, dc);
        ui.lineH = tm.tmHeight + tm.tmExternalLeading + Scale(2);
    }

    g_stopEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);

    WNDCLASSEXW wc = {sizeof wc};
    wc.lpfnWndProc = WndProc;
    wc.hInstance = instance;
    wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    wc.hIcon = LoadIconW(nullptr, IDI_APPLICATION);
    wc.hbrBackground = GetSysColorBrush(COLOR_BTNFACE);
    wc.lpszClassName = L"GipMonWindow";
    RegisterClassExW(&wc);

    HWND hwnd = CreateWindowExW(0, wc.lpszClassName, L"gipmon - Xbox GIP monitor (read-only)", WS_OVERLAPPEDWINDOW,
                                CW_USEDEFAULT, CW_USEDEFAULT, Scale(1100), Scale(720), nullptr, nullptr, instance,
                                nullptr);
    if (!hwnd) return 1;
    ShowWindow(hwnd, show);
    UpdateWindow(hwnd);
    SetForegroundWindow(hwnd);
    if (exitAfterSeconds > 0) SetTimer(hwnd, kTimerExit, UINT(exitAfterSeconds) * 1000, nullptr);

    std::thread reader(ReaderThread);

    MSG m;
    while (GetMessageW(&m, nullptr, 0, 0) > 0) {
        TranslateMessage(&m);
        DispatchMessageW(&m);
    }

    SetEvent(g_stopEvent);
    reader.join();
    LogWrite(Timestamp() + "  # gipmon exiting");
    {
        std::lock_guard<std::mutex> lock(g_logMu);
        if (g_log) fclose(g_log);
        g_log = nullptr;
    }
    DeleteObject(ui.uiFont);
    DeleteObject(ui.monoFont);
    DeleteObject(ui.gridPen);
    CloseHandle(g_stopEvent);
    return 0;
}
