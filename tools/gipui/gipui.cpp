// SPDX-License-Identifier: GPL-2.0
//
// gipui: a window for our own Xbox Wireless Adapter driver. It runs the driver
// (tools/gipdongle/driver.h) on a worker thread and shows:
//   - along the top: which driver the adapter is on, switching between WinUSB
//     and Microsoft's driver (through gipbind), starting and stopping ours,
//     pairing, and the virtual pad options;
//   - a row of virtual slots, each one of Windows' built-in virtual Xbox
//     controllers, showing what games see from it (its live XInput state) and
//     the controller plugged into it. Drag between slots to swap;
//   - the controllers, connected or remembered, in a 2 x 2 grid of large live
//     drawings of their buttons, triggers and sticks, in each one's colour.
//     Drag one onto a slot. Customize names it, sets its colour, and shows
//     its details, tests, power off and settings;
//   - the log, in a window of its own (Show log), with its newest line along
//     the bottom of the main window.
// It needs admin rights (virtual pads, driver switching), so it asks for them.
// Settings live in %LOCALAPPDATA%\XboxControllerCustom\gipui.ini.
// Drawn with Dear ImGui (MIT, third_party/imgui). See tools/gipui/README.md.

#include "../gipdongle/driver.h"

#include <d3d11.h>
#include <dxgi.h>
#include <fcntl.h>
#include <io.h>
#include <xinput.h>

#include <cmath>
#include <functional>
#include <set>
#include <string>

#include "imgui.h"
#include "imgui_impl_dx11.h"
#include "imgui_impl_win32.h"

#pragma comment(lib, "d3d11.lib")
#pragma comment(lib, "dxgi.lib")
#pragma comment(lib, "xinput.lib")

extern IMGUI_IMPL_API LRESULT ImGui_ImplWin32_WndProcHandler(HWND hWnd, UINT msg, WPARAM wParam, LPARAM lParam);

namespace {

// ---------------------------------------------------------------------------
// Log: everything printed to stdout (the driver, and gipbind run as a child)
// ---------------------------------------------------------------------------

class LogCapture {
public:
    bool Start() {
        SECURITY_ATTRIBUTES sa = {sizeof sa, nullptr, TRUE};
        HANDLE rd = nullptr;
        if (!CreatePipe(&rd, &wr_, &sa, 1 << 16)) return false;
        SetHandleInformation(rd, HANDLE_FLAG_INHERIT, 0);  // only the write end goes to children
        FILE* f = nullptr;
        freopen_s(&f, "NUL", "w", stdout);  // a GUI program starts without a usable stdout
        int fd = _open_osfhandle(reinterpret_cast<intptr_t>(wr_), _O_TEXT);
        if (fd < 0 || _dup2(fd, _fileno(stdout)) != 0) return false;
        setvbuf(stdout, nullptr, _IONBF, 0);
        SetStdHandle(STD_OUTPUT_HANDLE, wr_);
        std::thread([this, rd] { Read(rd); }).detach();
        return true;
    }
    HANDLE writeHandle() const { return wr_; }

    // Copies lines added since `*seen` (a running count) into out.
    void Take(std::vector<std::string>* out, size_t* seen) {
        std::lock_guard<std::mutex> lock(mu_);
        size_t first = total_ - lines_.size();
        if (*seen < first) *seen = first;
        for (size_t i = *seen - first; i < lines_.size(); ++i) out->push_back(lines_[i]);
        *seen = total_;
    }

private:
    void Read(HANDLE rd) {
        char buf[4096];
        std::string partial;
        DWORD n = 0;
        while (ReadFile(rd, buf, sizeof buf, &n, nullptr) && n) {
            partial.append(buf, n);
            size_t pos;
            while ((pos = partial.find('\n')) != std::string::npos) {
                std::string line = partial.substr(0, pos);
                if (!line.empty() && line.back() == '\r') line.pop_back();
                partial.erase(0, pos + 1);
                std::lock_guard<std::mutex> lock(mu_);
                lines_.push_back(std::move(line));
                ++total_;
                if (lines_.size() > 5000) lines_.pop_front();
            }
        }
    }
    HANDLE wr_ = nullptr;
    std::mutex mu_;
    std::deque<std::string> lines_;
    size_t total_ = 0;
};

LogCapture g_log;

// ---------------------------------------------------------------------------
// gipbind, run as a child process (driver switching and status)
// ---------------------------------------------------------------------------

std::wstring ExeDir() {
    wchar_t path[MAX_PATH];
    DWORD n = GetModuleFileNameW(nullptr, path, MAX_PATH);
    std::wstring s(path, n);
    size_t slash = s.find_last_of(L'\\');
    return slash == std::wstring::npos ? L"" : s.substr(0, slash + 1);
}

// Runs gipbind with the given arguments. Its output goes to the log, or into *out.
bool RunGipbind(const std::wstring& args, std::string* out, DWORD* exitCode) {
    std::wstring exe = ExeDir() + L"gipbind.exe";
    std::wstring cmd = L"\"" + exe + L"\" " + args;
    std::vector<wchar_t> cmdBuf(cmd.begin(), cmd.end());
    cmdBuf.push_back(0);
    SECURITY_ATTRIBUTES sa = {sizeof sa, nullptr, TRUE};
    HANDLE rd = nullptr, wr = nullptr;
    if (out) {
        if (!CreatePipe(&rd, &wr, &sa, 0)) return false;
        SetHandleInformation(rd, HANDLE_FLAG_INHERIT, 0);
    }
    STARTUPINFOW si = {};
    si.cb = sizeof si;
    si.dwFlags = STARTF_USESTDHANDLES;
    si.hStdOutput = si.hStdError = out ? wr : g_log.writeHandle();
    PROCESS_INFORMATION pi = {};
    BOOL ok = CreateProcessW(exe.c_str(), cmdBuf.data(), nullptr, nullptr, TRUE, CREATE_NO_WINDOW, nullptr, nullptr,
                             &si, &pi);
    if (wr) CloseHandle(wr);
    if (!ok) {
        if (rd) CloseHandle(rd);
        printf("Cannot run gipbind: %s\n", Err().c_str());
        return false;
    }
    if (rd) {
        char buf[4096];
        DWORD n = 0;
        while (ReadFile(rd, buf, sizeof buf, &n, nullptr) && n) out->append(buf, n);
        CloseHandle(rd);
    }
    WaitForSingleObject(pi.hProcess, INFINITE);
    DWORD code = 1;
    GetExitCodeProcess(pi.hProcess, &code);
    if (exitCode) *exitCode = code;
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    return true;
}

struct AdapterStatus {
    bool known = false, present = false, onWinUsb = false;
    std::string mode, running;
};

std::mutex g_adapterMu;
AdapterStatus g_adapter;
std::atomic<bool> g_toolBusy{false};

std::string Field(const std::string& text, const char* name) {
    size_t p = text.find(name);
    if (p == std::string::npos) return "";
    p += strlen(name);
    while (p < text.size() && text[p] == ' ') ++p;
    size_t e = text.find_first_of("\r\n", p);
    return text.substr(p, e == std::string::npos ? std::string::npos : e - p);
}

void RefreshAdapter() {
    std::string out;
    AdapterStatus s;
    if (RunGipbind(L"status", &out, nullptr)) {
        s.known = true;
        s.present = out.find("not plugged in") == std::string::npos;
        s.mode = Field(out, "Mode:");
        s.running = Field(out, "Running:");
        s.onWinUsb = s.mode.find("WinUSB") != std::string::npos;
    }
    std::lock_guard<std::mutex> lock(g_adapterMu);
    g_adapter = s;
}

// Runs gipbind with `args` in the background, then refreshes the adapter status.
void GipbindAsync(const wchar_t* args) {
    if (g_toolBusy.exchange(true)) return;
    std::wstring a = args;
    std::thread([a] {
        if (!a.empty()) {
            printf("> gipbind %ls\n", a.c_str());
            DWORD code = 0;
            if (RunGipbind(a, nullptr, &code)) printf("> gipbind %ls finished (exit code %lu)\n", a.c_str(), code);
        }
        RefreshAdapter();
        g_toolBusy = false;
    }).detach();
}

// ---------------------------------------------------------------------------
// The driver, on its own thread
// ---------------------------------------------------------------------------

class DriverHost {
public:
    enum class State { kStopped, kStarting, kRunning, kStopping };
    struct Options {
        bool bridge = true, autoAssign = true;
        std::array<Slot, kSlots> slots = {};
        std::map<Mac, ControllerSettings> settings;
    };

    ~DriverHost() {
        RequestStop(false);
        if (thread_.joinable()) thread_.join();
    }

    State state() const { return state_.load(); }

    std::string error() {
        std::lock_guard<std::mutex> lock(errMu_);
        return error_;
    }

    void Start(const Options& o) {
        if (state_ != State::kStopped) return;
        if (thread_.joinable()) thread_.join();
        {
            std::lock_guard<std::mutex> lock(cmdMu_);
            cmds_.clear();
        }
        stop_ = false;
        powerOff_ = false;
        state_ = State::kStarting;
        thread_ = std::thread([this, o] { Run(o); });
    }

    void RequestStop(bool powerOff) {
        if (state_ == State::kStopped) return;
        powerOff_ = powerOff;
        stop_ = true;
        inbox_.Wake();
    }

    // Runs `fn` on the driver's thread, under its lock.
    void Post(std::function<void(Radio&)> fn) {
        if (state_ != State::kRunning) return;
        {
            std::lock_guard<std::mutex> lock(cmdMu_);
            cmds_.push_back(std::move(fn));
        }
        inbox_.Wake();
    }

    // Copies the driver's state for the window (UI thread only). It never waits
    // for the driver: while the driver thread is busy (creating or removing a
    // virtual pad can take a while, and Windows may need this thread to keep
    // running meanwhile), it returns the last copy.
    bool Snapshot(RadioView* r, std::vector<ControllerView>* c, std::array<SlotView, kSlots>* s) {
        std::unique_lock<std::mutex> lock(mu_, std::try_to_lock);
        if (lock.owns_lock()) {
            haveCopy_ = radio_ != nullptr;
            if (radio_) radio_->Snapshot(&copyR_, &copyC_, &copyS_);
            lastFresh_ = GetTickCount64();
        }
        if (!haveCopy_) return false;
        *r = copyR_;
        *c = copyC_;
        *s = copyS_;
        return true;
    }

    // How long since Snapshot last got a fresh copy (UI thread only).
    ULONGLONG BusyMs() const { return GetTickCount64() - lastFresh_; }

private:
    void Fail(const std::string& what) {
        printf("%s\n", what.c_str());
        std::lock_guard<std::mutex> lock(errMu_);
        error_ = what;
    }

    void Handle(Radio& radio, const Message& m) {
        radio.SetRxTime(m.rxQpc);
        radio.HandleMessage(m.data.data(), m.data.size());
    }

    void Run(Options o) {
        // The virtual pad DLL uses COM. COM is deliberately never uninitialized on
        // this thread: the DLL keeps COM objects alive after RemoveController.
        CoInitializeEx(nullptr, COINIT_MULTITHREADED);
        printf("Starting the driver...\n");
        {
            std::lock_guard<std::mutex> lock(errMu_);
            error_.clear();
        }
        std::vector<uint8_t> fw;
        Dongle d;
        if (!LoadFirmwareFile(&fw) || !d.Open() || !PrintIdentity(d) || !StartFirmware(d, fw)) {
            Fail("The driver could not start. Is the adapter on WinUSB? (See the log.)");
            state_ = State::kStopped;
            return;
        }
        d.FlushInPipes();
        g_inbox = &inbox_;
        std::atomic<bool> readersStop{false};
        std::thread events(PipeReader, d.usb(), kEpInEvents, kEventBufLen, &readersStop, &inbox_);
        std::thread frames(PipeReader, d.usb(), kEpInWlan, kWlanBufLen, &readersStop, &inbox_);

        Radio radio(d);
        radio.SetRumbleTest(RumbleTest::kNone);
        radio.LoadSlots(o.slots);
        radio.LoadSettings(o.settings);
        radio.SetAutoAssign(o.autoAssign);
        if (o.bridge) radio.SetBridge(true);
        if (radio.Init() && radio.TogglePairing(true)) {
            {
                std::lock_guard<std::mutex> lock(mu_);
                radio_ = &radio;
            }
            state_ = State::kRunning;
            printf("Driver running. Turn a controller on.\n");
            Message m;
            while (!stop_) {
                bool got = inbox_.Pop(&m, radio.RumblePending() ? 2 : 20);
                std::deque<std::function<void(Radio&)>> cmds;
                {
                    std::lock_guard<std::mutex> lock(cmdMu_);
                    cmds.swap(cmds_);
                }
                std::lock_guard<std::mutex> lock(mu_);
                if (got) Handle(radio, m);
                for (auto& fn : cmds) fn(radio);
                radio.PumpRumble();
                radio.Tick();
            }
            state_ = State::kStopping;
            if (powerOff_) {
                {
                    std::lock_guard<std::mutex> lock(mu_);
                    radio.PowerOffClients();
                }
                ULONGLONG end = GetTickCount64() + 5000;
                for (;;) {
                    {
                        std::lock_guard<std::mutex> lock(mu_);
                        if (!radio.HasClients() || GetTickCount64() >= end) break;
                    }
                    if (inbox_.Pop(&m, 100)) {
                        std::lock_guard<std::mutex> lock(mu_);
                        Handle(radio, m);
                    }
                }
            }
            std::lock_guard<std::mutex> lock(mu_);
            radio.Shutdown();
            radio.PrintSummary();
            radio_ = nullptr;
        } else {
            Fail("Radio init failed. (See the log.)");
        }
        readersStop = true;
        events.join();
        frames.join();
        g_inbox = nullptr;
        printf("Driver stopped.\n");
        state_ = State::kStopped;
    }

    std::thread thread_;
    std::atomic<State> state_{State::kStopped};
    std::atomic<bool> stop_{false}, powerOff_{false};
    std::mutex mu_, cmdMu_, errMu_;
    Radio* radio_ = nullptr;
    Inbox inbox_;
    std::deque<std::function<void(Radio&)>> cmds_;
    std::string error_;
    // Snapshot's last copy (UI thread only)
    bool haveCopy_ = false;
    RadioView copyR_;
    std::vector<ControllerView> copyC_;
    std::array<SlotView, kSlots> copyS_ = {};
    ULONGLONG lastFresh_ = 0;
};

DriverHost g_driver;

// ---------------------------------------------------------------------------
// Settings file
// ---------------------------------------------------------------------------

struct Config {
    bool bridge = true, autoAssign = true;
    std::array<Slot, kSlots> slots = {};  // assigned, addr and reserve are used
    std::map<Mac, ControllerSettings> settings;
    std::map<Mac, std::string> models;  // the last model seen per address, for display
    std::map<Mac, uint32_t> colors;     // body colour (0xRRGGBB) chosen in Customize
};

Config g_config;

std::wstring ConfigPath() {
    wchar_t base[MAX_PATH] = {};
    GetEnvironmentVariableW(L"LOCALAPPDATA", base, MAX_PATH);
    std::wstring dir = std::wstring(base) + L"\\XboxControllerCustom";
    CreateDirectoryW(dir.c_str(), nullptr);
    return dir + L"\\gipui.ini";
}

bool ParseMac(const std::string& s, Mac* m) {
    unsigned v[6];
    if (sscanf_s(s.c_str(), "%x:%x:%x:%x:%x:%x", &v[0], &v[1], &v[2], &v[3], &v[4], &v[5]) != 6) return false;
    for (int i = 0; i < 6; ++i) (*m)[size_t(i)] = uint8_t(v[i]);
    return true;
}

void LoadConfig() {
    FILE* f = nullptr;
    if (_wfopen_s(&f, ConfigPath().c_str(), L"r") != 0 || !f) return;
    char line[512];
    while (fgets(line, sizeof line, f)) {
        std::string s = line;
        while (!s.empty() && (s.back() == '\n' || s.back() == '\r')) s.pop_back();
        size_t eq = s.find('=');
        if (eq == std::string::npos) continue;
        std::string key = s.substr(0, eq), val = s.substr(eq + 1);
        Mac m;
        if (key == "bridge") {
            g_config.bridge = val == "1";
        } else if (key == "autoassign") {
            g_config.autoAssign = val == "1";
        } else if (key.size() == 5 && key.compare(0, 4, "slot") == 0) {
            int i = key[4] - '1';
            if (i >= 0 && i < kSlots && ParseMac(val, &m)) {
                g_config.slots[size_t(i)].assigned = true;
                g_config.slots[size_t(i)].addr = m;
            }
        } else if (key.size() == 13 && key.compare(0, 4, "slot") == 0 && key.compare(5, 8, ".reserve") == 0) {
            int i = key[4] - '1';
            if (i >= 0 && i < kSlots) g_config.slots[size_t(i)].reserve = val == "1";
        } else if (key.compare(0, 4, "pad.") == 0 && key.size() > 21 && ParseMac(key.substr(4, 17), &m)) {
            std::string field = key.substr(22);
            ControllerSettings& cs = g_config.settings[m];
            if (field == "name") cs.name = val;
            if (field == "rumble") cs.rumble = val == "1";
            if (field == "led") cs.ledBrightness = uint8_t(std::clamp(atoi(val.c_str()), 0, 50));
            if (field == "model") g_config.models[m] = val;
            if (field == "color") g_config.colors[m] = uint32_t(strtoul(val.c_str(), nullptr, 16)) & 0xFFFFFF;
            if (field == "deadzones") {  // left stick, right stick, LT, RT: inner and outer each
                int v[8] = {};
                if (sscanf_s(val.c_str(), "%d,%d,%d,%d,%d,%d,%d,%d", &v[0], &v[1], &v[2], &v[3], &v[4], &v[5], &v[6],
                             &v[7]) == 8) {
                    auto pct = [](int x) { return uint8_t(std::clamp(x, 0, 50)); };
                    for (int k = 0; k < 2; ++k) {
                        cs.stickInner[k] = pct(v[2 * k]);
                        cs.stickOuter[k] = pct(v[2 * k + 1]);
                        cs.triggerInner[k] = pct(v[4 + 2 * k]);
                        cs.triggerOuter[k] = pct(v[5 + 2 * k]);
                    }
                }
            }
        }
    }
    fclose(f);
}

void SaveConfig() {
    FILE* f = nullptr;
    if (_wfopen_s(&f, ConfigPath().c_str(), L"w") != 0 || !f) return;
    fprintf(f, "bridge=%d\nautoassign=%d\n", g_config.bridge ? 1 : 0, g_config.autoAssign ? 1 : 0);
    for (int i = 0; i < kSlots; ++i) {
        const Slot& s = g_config.slots[size_t(i)];
        if (s.assigned) fprintf(f, "slot%d=%s\n", i + 1, MacText(s.addr.data()).c_str());
        fprintf(f, "slot%d.reserve=%d\n", i + 1, s.reserve ? 1 : 0);
    }
    std::map<Mac, bool> all;
    for (const auto& kv : g_config.settings) all[kv.first] = true;
    for (const auto& kv : g_config.models) all[kv.first] = true;
    for (const auto& kv : g_config.colors) all[kv.first] = true;
    for (const auto& kv : all) {
        std::string m = MacText(kv.first.data());
        auto s = g_config.settings.find(kv.first);
        if (s != g_config.settings.end()) {
            fprintf(f, "pad.%s.name=%s\npad.%s.rumble=%d\npad.%s.led=%u\n", m.c_str(), s->second.name.c_str(), m.c_str(),
                    s->second.rumble ? 1 : 0, m.c_str(), s->second.ledBrightness);
            const ControllerSettings& d = s->second;
            fprintf(f, "pad.%s.deadzones=%u,%u,%u,%u,%u,%u,%u,%u\n", m.c_str(), d.stickInner[0], d.stickOuter[0],
                    d.stickInner[1], d.stickOuter[1], d.triggerInner[0], d.triggerOuter[0], d.triggerInner[1],
                    d.triggerOuter[1]);
        }
        auto md = g_config.models.find(kv.first);
        if (md != g_config.models.end()) fprintf(f, "pad.%s.model=%s\n", m.c_str(), md->second.c_str());
        auto col = g_config.colors.find(kv.first);
        if (col != g_config.colors.end()) fprintf(f, "pad.%s.color=%06X\n", m.c_str(), unsigned(col->second));
    }
    fclose(f);
}

// ---------------------------------------------------------------------------
// Drawing a controller
// ---------------------------------------------------------------------------

// GIP button bits (xone's gamepad driver); the guide button travels separately.
constexpr uint16_t kBtnMenu = 1u << 2, kBtnView = 1u << 3, kBtnA = 1u << 4, kBtnB = 1u << 5, kBtnX = 1u << 6,
                   kBtnY = 1u << 7, kBtnUp = 1u << 8, kBtnDown = 1u << 9, kBtnLeft = 1u << 10, kBtnRight = 1u << 11,
                   kBtnLB = 1u << 12, kBtnRB = 1u << 13, kBtnLS = 1u << 14, kBtnRS = 1u << 15;

struct PadState {
    uint16_t buttons = 0, lt = 0, rt = 0;  // triggers 0-1023
    int16_t lx = 0, ly = 0, rx = 0, ry = 0;
    bool guide = false;
};

PadState FromGip(const uint8_t* in, bool guide) {
    PadState s;
    s.buttons = gip::Rd16(in);
    s.lt = gip::Rd16(in + 2);
    s.rt = gip::Rd16(in + 4);
    s.lx = int16_t(gip::Rd16(in + 6));
    s.ly = int16_t(gip::Rd16(in + 8));
    s.rx = int16_t(gip::Rd16(in + 10));
    s.ry = int16_t(gip::Rd16(in + 12));
    s.guide = guide;
    return s;
}

PadState FromXInput(const XINPUT_GAMEPAD& g) {
    static const struct {
        WORD x;
        uint16_t gip;
    } kMap[] = {{XINPUT_GAMEPAD_A, kBtnA},
                {XINPUT_GAMEPAD_B, kBtnB},
                {XINPUT_GAMEPAD_X, kBtnX},
                {XINPUT_GAMEPAD_Y, kBtnY},
                {XINPUT_GAMEPAD_DPAD_UP, kBtnUp},
                {XINPUT_GAMEPAD_DPAD_DOWN, kBtnDown},
                {XINPUT_GAMEPAD_DPAD_LEFT, kBtnLeft},
                {XINPUT_GAMEPAD_DPAD_RIGHT, kBtnRight},
                {XINPUT_GAMEPAD_LEFT_SHOULDER, kBtnLB},
                {XINPUT_GAMEPAD_RIGHT_SHOULDER, kBtnRB},
                {XINPUT_GAMEPAD_LEFT_THUMB, kBtnLS},
                {XINPUT_GAMEPAD_RIGHT_THUMB, kBtnRS},
                {XINPUT_GAMEPAD_BACK, kBtnView},
                {XINPUT_GAMEPAD_START, kBtnMenu}};
    PadState s;
    for (const auto& m : kMap)
        if (g.wButtons & m.x) s.buttons = uint16_t(s.buttons | m.gip);
    s.lt = uint16_t(g.bLeftTrigger * 1023 / 255);
    s.rt = uint16_t(g.bRightTrigger * 1023 / 255);
    s.lx = g.sThumbLX;
    s.ly = g.sThumbLY;
    s.rx = g.sThumbRX;
    s.ry = g.sThumbRY;
    return s;
}

ImU32 Dim(ImU32 c, bool dim) {
    if (!dim) return c;
    ImVec4 v = ImGui::ColorConvertU32ToFloat4(c);
    return ImGui::ColorConvertFloat4ToU32(ImVec4(v.x * 0.45f, v.y * 0.45f, v.z * 0.45f, v.w));
}

// An outline that stands out from a body colour: darker for light bodies,
// lighter for dark ones.
ImU32 EdgeFor(ImU32 c) {
    const ImVec4 v = ImGui::ColorConvertU32ToFloat4(c);
    if (0.299f * v.x + 0.587f * v.y + 0.114f * v.z > 0.55f)
        return ImGui::ColorConvertFloat4ToU32(ImVec4(v.x * 0.6f, v.y * 0.6f, v.z * 0.6f, 1));
    return ImGui::ColorConvertFloat4ToU32(
        ImVec4(v.x + (1 - v.x) * 0.35f, v.y + (1 - v.y) * 0.35f, v.z + (1 - v.z) * 0.35f, 1));
}

// Our own schematic drawing (not Microsoft's artwork), laid out on a 300 x 200
// grid and scaled to `width`, with its top left at `o`. `color` is the body
// colour (0 for the default slate). Labels are left off when it is drawn small.
void DrawPadAt(ImDrawList* dl, ImVec2 o, const PadState& s, float width, bool live, ImU32 color = 0) {
    float k = width / 300.0f;
    const bool labels = k >= 0.45f;
    auto P = [&](float x, float y) { return ImVec2(o.x + x * k, o.y + y * k); };
    bool dim = !live;
    const ImU32 body = Dim(color ? color : IM_COL32(52, 58, 70, 255), dim);
    const ImU32 edge = Dim(color ? EdgeFor(color) : IM_COL32(90, 98, 112, 255), dim);
    const ImU32 idle = Dim(IM_COL32(78, 86, 100, 255), dim), hot = Dim(IM_COL32(120, 200, 255, 255), dim);
    const ImU32 text = Dim(IM_COL32(230, 235, 240, 255), dim);
    auto on = [&](uint16_t bit) { return (s.buttons & bit) != 0; };

    // triggers (fill rises with the pull) and bumpers
    for (int side = 0; side < 2; ++side) {
        float x0 = side ? 195.0f : 70.0f;
        float pull = float(side ? s.rt : s.lt) / 1023.0f;
        dl->AddRectFilled(P(x0, 2), P(x0 + 36, 22), idle, 5 * k);
        if (pull > 0.004f) dl->AddRectFilled(P(x0, 22 - 20 * pull), P(x0 + 36, 22), hot, 5 * k);
        if (labels) dl->AddText(ImGui::GetFont(), 12 * k, P(x0 + 10, 5), text, side ? "RT" : "LT");
        bool b = on(side ? kBtnRB : kBtnLB);
        float bx = side ? 180.0f : 55.0f;
        dl->AddRectFilled(P(bx, 25), P(bx + 65, 38), b ? hot : idle, 6 * k);
        if (labels) dl->AddText(ImGui::GetFont(), 11 * k, P(bx + 25, 25), text, side ? "RB" : "LB");
    }
    // body: one outline, right half as cubic curves from the top centre to the
    // bottom centre, then the same curves mirrored back up the left side
    static const float kHalf[][6] = {
        {190, 34, 222, 34, 240, 38},   // top edge to the right shoulder
        {262, 44, 276, 90, 280, 128},  // outer side
        {286, 166, 276, 194, 254, 192},  // round the end of the grip
        {234, 190, 226, 160, 212, 150},  // inner edge of the grip
        {196, 142, 170, 146, 150, 146},  // bottom edge to the centre
    };
    auto outline = [&] {
        dl->PathLineTo(P(150, 36));
        for (const auto& c : kHalf) dl->PathBezierCubicCurveTo(P(c[0], c[1]), P(c[2], c[3]), P(c[4], c[5]));
        for (int i = 4; i >= 0; --i) {  // mirrored, walked backwards
            const float* c = kHalf[i];
            const float* prev = i ? kHalf[i - 1] + 4 : nullptr;
            float ex = prev ? 300 - prev[0] : 150, ey = prev ? prev[1] : 36;
            dl->PathBezierCubicCurveTo(P(300 - c[2], c[3]), P(300 - c[0], c[1]), P(ex, ey));
        }
        dl->_Path.pop_back();  // the walk ends on the starting point; the fill and stroke close it
    };
    outline();
    dl->PathFillConcave(body);
    outline();
    dl->PathStroke(edge, 1.5f * k, ImDrawFlags_Closed);

    // sticks: base ring, knob moved by the stick, lit when clicked
    auto stick = [&](float cx, float cy, int16_t x, int16_t y, bool click) {
        dl->AddCircleFilled(P(cx, cy), 21 * k, IM_COL32(30, 33, 40, 255), 32);
        float dx = float(x) / 32768.0f * 11.0f, dy = -float(y) / 32768.0f * 11.0f;
        dl->AddCircleFilled(P(cx + dx, cy + dy), 13 * k, click ? hot : idle, 32);
        dl->AddCircle(P(cx + dx, cy + dy), 13 * k, edge, 32, 1.2f * k);
    };
    stick(95, 80, s.lx, s.ly, on(kBtnLS));
    stick(182, 120, s.rx, s.ry, on(kBtnRS));

    // D-pad
    const float dx = 120, dy = 120;
    dl->AddRectFilled(P(dx - 6, dy - 6), P(dx + 6, dy + 6), idle);
    dl->AddRectFilled(P(dx - 6, dy - 20), P(dx + 6, dy - 6), on(kBtnUp) ? hot : idle, 2 * k);
    dl->AddRectFilled(P(dx - 6, dy + 6), P(dx + 6, dy + 20), on(kBtnDown) ? hot : idle, 2 * k);
    dl->AddRectFilled(P(dx - 20, dy - 6), P(dx - 6, dy + 6), on(kBtnLeft) ? hot : idle, 2 * k);
    dl->AddRectFilled(P(dx + 6, dy - 6), P(dx + 20, dy + 6), on(kBtnRight) ? hot : idle, 2 * k);

    // face buttons in their usual colours, bright when pressed
    auto face = [&](float cx, float cy, bool b, ImU32 col, const char* label) {
        ImVec4 c = ImGui::ColorConvertU32ToFloat4(col);
        ImU32 off = Dim(ImGui::ColorConvertFloat4ToU32(ImVec4(c.x * 0.35f, c.y * 0.35f, c.z * 0.35f, 1)), dim);
        dl->AddCircleFilled(P(cx, cy), 9.5f * k, b ? Dim(col, dim) : off, 24);
        if (labels) dl->AddText(ImGui::GetFont(), 12 * k, P(cx - 3.5f, cy - 7), text, label);
    };
    face(218, 62, on(kBtnY), IM_COL32(236, 196, 60, 255), "Y");
    face(236, 80, on(kBtnB), IM_COL32(226, 74, 60, 255), "B");
    face(218, 98, on(kBtnA), IM_COL32(110, 196, 74, 255), "A");
    face(200, 80, on(kBtnX), IM_COL32(64, 146, 228, 255), "X");

    // view, menu and the Xbox button
    dl->AddCircleFilled(P(134, 76), 6 * k, on(kBtnView) ? hot : idle, 16);
    dl->AddCircleFilled(P(166, 76), 6 * k, on(kBtnMenu) ? hot : idle, 16);
    dl->AddCircleFilled(P(150, 52), 11 * k, s.guide ? IM_COL32(245, 245, 245, 255) : idle, 24);
    dl->AddCircle(P(150, 52), 11 * k, edge, 24, 1.2f * k);
}

// The same, at the cursor, reserving its space in the current window.
void DrawPad(const PadState& s, float width, bool live, ImU32 color = 0) {
    ImVec2 o = ImGui::GetCursorScreenPos();
    ImGui::Dummy(ImVec2(width, width * 2.0f / 3.0f));
    DrawPadAt(ImGui::GetWindowDrawList(), o, s, width, live, color);
}

const char* ModelName(uint16_t vid, uint16_t pid) {
    if (vid != 0x045E) return "Controller";
    switch (pid) {
    case 0x02D1: return "Xbox One controller (2013)";
    case 0x02DD: return "Xbox One controller (2015)";
    case 0x02E3: return "Xbox Elite controller";
    case 0x02EA: return "Xbox One S controller";
    case 0x0B00: return "Xbox Elite Series 2";
    case 0x0B12: return "Xbox Series X|S controller";
    default: return "Xbox controller";
    }
}

std::string DisplayName(const Mac& m) {
    auto s = g_config.settings.find(m);
    if (s != g_config.settings.end() && !s->second.name.empty()) return s->second.name;
    auto md = g_config.models.find(m);
    if (md != g_config.models.end()) return md->second;
    return MacText(m.data());
}

// ---------------------------------------------------------------------------
// The main window: adapter and driver controls along the top, the virtual
// slots in a row under them (each showing what games see), the controllers
// below that (drag one onto a slot; Customize names it and shows its
// details), and the newest log line along the bottom.
// ---------------------------------------------------------------------------

static_assert(kSlots == 4, "the slot row is laid out for four slots");

struct Ui {
    std::vector<std::string> log;  // everything printed, newest last
    size_t logSeen = 0;
    bool logOpen = false, logFollow = true;
    char logFilter[96] = {};
    std::map<Mac, std::array<char, 64>> nameEdits;
    Mac customize = {};          // the controller in the Customize dialog
    bool customizeOpen = false;  // open the dialog this frame
    bool forgetPending = false;
    Mac forget = {};
    XINPUT_STATE xin[XUSER_MAX_COUNT] = {};
    bool xinOn[XUSER_MAX_COUNT] = {};
    // The XInput player each slot's virtual pad turned out to be (-1: not known
    // yet), and the controller the slot had when that was worked out.
    int slotPlayer[kSlots] = {-1, -1, -1, -1};
    Mac slotPlayerFor[kSlots] = {};
};

Ui g_ui;

constexpr const char* kPayload = "GIP_CONTROLLER";  // drag and drop: a controller's address
const ImU32 kText = IM_COL32(230, 235, 240, 255), kMuted = IM_COL32(138, 146, 158, 255);
const ImU32 kLive = IM_COL32(93, 202, 165, 255);
constexpr uint16_t kAllButtons = kBtnMenu | kBtnView | kBtnA | kBtnB | kBtnX | kBtnY | kBtnUp | kBtnDown | kBtnLeft |
                                 kBtnRight | kBtnLB | kBtnRB | kBtnLS | kBtnRS;

// Sizes below are written for 100% and scaled with the font (DPI).
float U() { return ImGui::GetFontSize() / 17.0f; }

void ApplySettings(const Mac& m, const ControllerSettings& s) {
    g_config.settings[m] = s;
    SaveConfig();
    g_driver.Post([m, s](Radio& r) { r.SetSettings(m, s); });
}

int SlotOf(const Mac& m) {
    for (int i = 0; i < kSlots; ++i)
        if (g_config.slots[size_t(i)].assigned && g_config.slots[size_t(i)].addr == m) return i;
    return -1;
}

void PlugIn(int slot, const Mac& m) {
    for (auto& other : g_config.slots)  // a controller feeds one slot
        if (other.assigned && other.addr == m) {
            other.assigned = false;
            other.addr = {};
        }
    Slot& cfg = g_config.slots[size_t(slot)];
    cfg.assigned = true;
    cfg.addr = m;
    SaveConfig();
    g_driver.Post([slot, m](Radio& r) { r.AssignSlot(slot, true, m); });
}

void Unplug(int slot) {
    Slot& cfg = g_config.slots[size_t(slot)];
    cfg.assigned = false;
    cfg.addr = {};
    SaveConfig();
    g_driver.Post([slot](Radio& r) { r.AssignSlot(slot, false, {}); });
}

// Puts controller `m` in slot `to`. If it is in another slot already, the two
// slots swap what they hold (into an empty slot, it just moves); the driver
// keeps each slot's virtual pad for that. Otherwise it takes the slot, and
// whoever had it is unplugged.
void DropOnSlot(int to, const Mac& m) {
    const int from = SlotOf(m);
    if (from == to) return;
    if (from < 0) {
        PlugIn(to, m);
        return;
    }
    Slot& a = g_config.slots[size_t(from)];
    Slot& b = g_config.slots[size_t(to)];
    std::swap(a.assigned, b.assigned);
    std::swap(a.addr, b.addr);
    SaveConfig();
    g_driver.Post([from, to](Radio& r) { r.SwapSlots(from, to); });
}

std::string Duration(ULONGLONG ms) {
    ULONGLONG s = ms / 1000;
    char b[48];
    if (s < 60)
        snprintf(b, sizeof b, "%llu s", s);
    else if (s < 3600)
        snprintf(b, sizeof b, "%llu min", s / 60);
    else
        snprintf(b, sizeof b, "%llu h %llu min", s / 3600, s / 60 % 60);
    return b;
}

bool ContainsNoCase(const std::string& s, const char* needle) {
    size_t n = strlen(needle);
    if (!n) return true;
    return std::search(s.begin(), s.end(), needle, needle + n, [](char a, char b) {
               return tolower(static_cast<unsigned char>(a)) == tolower(static_cast<unsigned char>(b));
           }) != s.end();
}

bool HasNickname(const Mac& m) {
    auto s = g_config.settings.find(m);
    return s != g_config.settings.end() && !s->second.name.empty();
}

std::string ModelOf(const Mac& m, const ControllerView* c) {
    if (c && c->pid) return ModelName(c->vid, c->pid);
    auto md = g_config.models.find(m);
    return md != g_config.models.end() ? md->second : std::string();
}

std::string Title(const Mac& m, const ControllerView* c) {
    if (c && !c->pid && !HasNickname(m)) return "Connecting...";
    return DisplayName(m);
}

// ---- what games see --------------------------------------------------------

// XInput, read on a thread of its own: reading a player whose virtual pad is
// being created or removed can block, and the window must keep drawing.
class XInputPoller {
public:
    XInputPoller() { std::thread([this] { Run(); }).detach(); }
    void Read(XINPUT_STATE* states, bool* on) {
        std::lock_guard<std::mutex> lock(mu_);
        memcpy(states, state_, sizeof state_);
        memcpy(on, on_, sizeof on_);
    }

private:
    void Run() {
        XINPUT_STATE state[XUSER_MAX_COUNT] = {};
        bool on[XUSER_MAX_COUNT] = {};
        ULONGLONG nextProbe[XUSER_MAX_COUNT] = {};
        for (;;) {
            const ULONGLONG now = GetTickCount64();
            for (DWORD i = 0; i < XUSER_MAX_COUNT; ++i)
                if (on[i] || now >= nextProbe[i]) {  // an empty player is slow to read: try those once a second
                    on[i] = XInputGetState(i, &state[i]) == ERROR_SUCCESS;
                    if (!on[i]) nextProbe[i] = now + 1000;
                }
            {
                std::lock_guard<std::mutex> lock(mu_);
                memcpy(state_, state, sizeof state_);
                memcpy(on_, on, sizeof on_);
            }
            Sleep(5);
        }
    }
    std::mutex mu_;
    XINPUT_STATE state_[XUSER_MAX_COUNT] = {};
    bool on_[XUSER_MAX_COUNT] = {};
};

void PollXInput() {
    static XInputPoller* poller = new XInputPoller();  // runs until the process exits; never destroyed
    poller->Read(g_ui.xin, g_ui.xinOn);
}

// True when an XInput state is what we sent: XInput carries the same buttons
// and sticks, and the triggers at 8 bits instead of 10.
bool SameState(const PadState& x, const PadState& sent) {
    auto close = [](int a, int b, int tolerance) { return std::abs(a - b) <= tolerance; };
    return (x.buttons & kAllButtons) == (sent.buttons & kAllButtons) && close(x.lt, sent.lt, 8) &&
           close(x.rt, sent.rt, 8) && close(x.lx, sent.lx, 2) && close(x.ly, sent.ly, 2) && close(x.rx, sent.rx, 2) &&
           close(x.ry, sent.ry, 2);
}

// Works out which XInput player each slot's virtual pad is: the one player
// whose state is exactly what the slot last sent. Resting sticks are never
// quite centred, so this settles almost at once. While it can't tell (two
// pads sending the same thing), the last answer stands.
void MatchPlayers(const std::array<SlotView, kSlots>& sv, bool running) {
    for (int s = 0; s < kSlots; ++s) {
        const SlotView& v = sv[size_t(s)];
        int& player = g_ui.slotPlayer[s];
        if (!running || !v.padActive || v.addr != g_ui.slotPlayerFor[s]) {
            player = -1;
            g_ui.slotPlayerFor[s] = v.addr;
            if (!running || !v.padActive) continue;
        }
        const PadState sent = FromGip(v.sent, false);  // as sent, deadzones applied
        int found = -1, matches = 0;
        for (int p = 0; p < int(XUSER_MAX_COUNT); ++p)
            if (g_ui.xinOn[p] && SameState(FromXInput(g_ui.xin[p].Gamepad), sent)) {
                found = p;
                ++matches;
            }
        if (matches == 1) {
            for (int o = 0; o < kSlots; ++o)
                if (g_ui.slotPlayer[o] == found) g_ui.slotPlayer[o] = -1;
            player = found;
        }
        if (player >= 0 && !g_ui.xinOn[player]) player = -1;
    }
}

// ---- drawing helpers -------------------------------------------------------

void DashedLine(ImDrawList* dl, ImVec2 a, ImVec2 b, ImU32 col, float thick, float dash) {
    float dx = b.x - a.x, dy = b.y - a.y, len = sqrtf(dx * dx + dy * dy);
    if (len <= 0) return;
    for (float d = 0; d < len; d += dash * 2) {
        float e = std::min(len, d + dash);
        dl->AddLine(ImVec2(a.x + dx * d / len, a.y + dy * d / len), ImVec2(a.x + dx * e / len, a.y + dy * e / len), col,
                    thick);
    }
}

void DashedRect(ImDrawList* dl, ImVec2 a, ImVec2 b, ImU32 col, float thick, float dash) {
    DashedLine(dl, a, ImVec2(b.x, a.y), col, thick, dash);
    DashedLine(dl, ImVec2(b.x, a.y), b, col, thick, dash);
    DashedLine(dl, b, ImVec2(a.x, b.y), col, thick, dash);
    DashedLine(dl, ImVec2(a.x, b.y), a, col, thick, dash);
}

// A dashed line along a closed path, the dashes running on round its corners.
// Each dash is drawn as one joined line, so thick dashes bend cleanly.
void DashedPolyline(ImDrawList* dl, const std::vector<ImVec2>& pts, ImU32 col, float thick, float dash, float gap) {
    float phase = 0;           // how far into the current dash and gap
    std::vector<ImVec2> run;  // the dash being drawn
    auto flush = [&] {
        if (run.size() >= 2) dl->AddPolyline(run.data(), int(run.size()), col, ImDrawFlags_None, thick);
        run.clear();
    };
    for (size_t i = 0; i < pts.size(); ++i) {
        const ImVec2 a = pts[i], b = pts[(i + 1) % pts.size()];
        const float dx = b.x - a.x, dy = b.y - a.y, len = sqrtf(dx * dx + dy * dy);
        for (float d = 0; d < len;) {
            const bool on = phase < dash;
            const float step = std::max(0.01f, std::min(len - d, (on ? dash : dash + gap) - phase));
            if (on) {
                if (run.empty()) run.push_back(ImVec2(a.x + dx * d / len, a.y + dy * d / len));
                const float e = std::min(len, d + step);
                run.push_back(ImVec2(a.x + dx * e / len, a.y + dy * e / len));
            }
            d += step;
            phase += step;
            if (on && phase >= dash - 0.001f) flush();
            if (phase >= dash + gap - 0.001f) phase = 0;
        }
    }
    flush();
}

// An empty slot: the dashed outline of a GameCube controller socket, a circle
// with its top cut flat and small rounded corners where the two meet. Centred
// in the w x h box at `o`.
void DrawPort(ImDrawList* dl, ImVec2 o, float w, float h, float u) {
    const float pi = 3.14159265f, cut = 0.7f;  // the flat top sits 0.7 radii above the centre
    const float r = std::min(w * 0.32f, h * 0.85f / (1 + cut)) * 0.64f;
    const float cx = o.x + w / 2, top = o.y + (h - r * (1 + cut)) / 2, cy = top + r * cut;
    const float side = asinf(cut), fillet = 6 * u, bend = 0.16f;  // corner: along the top, and round the circle
    std::vector<ImVec2> pts;
    auto circle = [&](float t) { return ImVec2(cx + r * cosf(t), cy + r * sinf(t)); };
    auto corner = [&](ImVec2 a, ImVec2 c, ImVec2 b) {  // a quadratic curve from a to b, pulled toward c
        for (int i = 0; i <= 6; ++i) {
            const float t = float(i) / 6, s = 1 - t;
            pts.push_back(ImVec2(s * s * a.x + 2 * s * t * c.x + t * t * b.x, s * s * a.y + 2 * s * t * c.y + t * t * b.y));
        }
    };
    const ImVec2 right = circle(-side), left = circle(pi + side);  // where the flat top meets the circle
    corner(ImVec2(right.x - fillet, top), right, circle(-side + bend));
    for (int i = 1; i < 48; ++i) {  // round the bottom, right to left
        const float t0 = -side + bend, t1 = pi + side - bend;
        pts.push_back(circle(t0 + (t1 - t0) * float(i) / 48));
    }
    corner(circle(pi + side - bend), left, ImVec2(left.x + fillet, top));
    DashedPolyline(dl, pts, IM_COL32(78, 86, 100, 255), 4.8f * u, 9 * u, 6 * u);  // closing it draws the flat top
}

// The body colour chosen for a controller in Customize, or 0 for none.
ImU32 ColorOf(const Mac& m) {
    auto it = g_config.colors.find(m);
    if (it == g_config.colors.end()) return 0;
    const uint32_t c = it->second;
    return IM_COL32((c >> 16) & 0xFF, (c >> 8) & 0xFF, c & 0xFF, 255);
}

// Shared width for the slot row and the controller grid, and its left edge,
// so the two line up in the middle of the window.
float ColumnWidth() { return std::min(ImGui::GetContentRegionAvail().x, 1200 * U()); }
float ColumnLeft(float width) {
    return ImGui::GetCursorPosX() + std::max(0.0f, (ImGui::GetContentRegionAvail().x - width) / 2);
}

void DrawTextCentered(ImDrawList* dl, float x0, float w, float y, const char* t, ImU32 col) {
    const float tw = ImGui::CalcTextSize(t).x;
    const ImVec4 clip(x0, y, x0 + w, y + ImGui::GetTextLineHeight() + 2);
    dl->AddText(ImGui::GetFont(), ImGui::GetFontSize(), ImVec2(x0 + std::max(0.0f, (w - tw) / 2), y), col, t, nullptr, 0,
                &clip);
}

// ---- the virtual slots -----------------------------------------------------

// The part of a slot card you can drag: what games see (or an empty port),
// and the controller's name.
float SlotPadWidth(float w) { return std::min(w, 190 * U()); }
float SlotArtHeight(float w) {
    const float u = U(), lh = ImGui::GetTextLineHeight();
    return SlotPadWidth(w) * 2 / 3 + 2 * u + lh + 4 * u + lh;
}

void DrawSlotCard(int i, const SlotView& v, bool running, ImVec2 size) {
    const float u = U();
    Slot& cfg = g_config.slots[size_t(i)];
    const bool padsOn = running && g_config.bridge;
    const bool live = padsOn && v.padActive && v.wcid, kept = padsOn && v.padActive && !v.wcid;
    const int player = g_ui.slotPlayer[i];
    const char* state = !cfg.assigned      ? "Empty"
                        : !running         ? "Driver stopped"
                        : !g_config.bridge ? "Virtual pads off"
                        : live             ? "Live"
                        : kept             ? "Kept, waiting"
                                           : "Waiting for it";
    ImGui::PushID(i);
    ImGui::PushStyleColor(ImGuiCol_ChildBg, ImVec4(0.11f, 0.12f, 0.15f, 1));
    ImGui::PushStyleColor(ImGuiCol_Border, cfg.assigned ? ImVec4(0.25f, 0.43f, 0.33f, 1) : ImVec4(0.23f, 0.25f, 0.30f, 1));
    ImGui::BeginChild("slot", size, ImGuiChildFlags_Borders,
                      ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoScrollWithMouse);
    ImDrawList* dl = ImGui::GetWindowDrawList();
    ImGui::Text("Slot %d", i + 1);
    ImGui::SameLine();
    ImGui::SetCursorPosX(ImGui::GetCursorPosX() +
                         std::max(0.0f, ImGui::GetContentRegionAvail().x - ImGui::CalcTextSize(state).x));
    if (live)
        ImGui::TextColored(ImGui::ColorConvertU32ToFloat4(kLive), "%s", state);
    else
        ImGui::TextDisabled("%s", state);

    const float w = ImGui::GetContentRegionAvail().x, lh = ImGui::GetTextLineHeight();
    const float padW = SlotPadWidth(w), padH = padW * 2 / 3;
    const ImU32 color = cfg.assigned ? ColorOf(cfg.addr) : 0;
    const ImVec2 p0 = ImGui::GetCursorScreenPos();
    ImGui::InvisibleButton("art", ImVec2(w, SlotArtHeight(w)));
    const bool hovered = ImGui::IsItemHovered();
    const bool seen = player >= 0;
    const PadState games = seen ? FromXInput(g_ui.xin[player].Gamepad) : PadState{};
    if (cfg.assigned) {
        if (hovered) ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
        if (ImGui::BeginDragDropSource()) {  // drag it to another slot
            ImGui::SetDragDropPayload(kPayload, cfg.addr.data(), cfg.addr.size());
            DrawPad(games, 140 * u, seen, color);
            ImGui::Text("%s, from slot %d", DisplayName(cfg.addr).c_str(), i + 1);
            ImGui::EndDragDropSource();
        }
    }
    if (hovered && padsOn && v.padActive && !seen && !ImGui::GetDragDropPayload())
        ImGui::SetTooltip("Press a button on its controller to find which XInput player it is");

    // What games see while a controller feeds the slot, otherwise an empty port;
    // then who is plugged in.
    float y = p0.y;
    if (live)
        DrawPadAt(dl, ImVec2(p0.x + (w - padW) / 2, y), games, padW, seen, color);
    else
        DrawPort(dl, ImVec2(p0.x + (w - padW) / 2, y), padW, padH, u);
    y += padH + 2 * u;
    char label[64];
    if (seen)
        snprintf(label, sizeof label, "Games see XInput player %d", player + 1);
    else if (padsOn && v.padActive)
        snprintf(label, sizeof label, "XInput player not found yet");
    else
        snprintf(label, sizeof label, "No virtual pad");
    DrawTextCentered(dl, p0.x, w, y, label, seen ? kLive : kMuted);
    y += lh + 4 * u;
    DrawTextCentered(dl, p0.x, w, y, cfg.assigned ? DisplayName(cfg.addr).c_str() : "Drop a controller here",
                     cfg.assigned ? kText : kMuted);

    if (cfg.assigned) {
        const ImGuiStyle& st = ImGui::GetStyle();
        float rowW = ImGui::GetFrameHeight() + st.ItemInnerSpacing.x + ImGui::CalcTextSize("Keep").x + st.ItemSpacing.x +
                     ImGui::CalcTextSize("Unplug").x + st.FramePadding.x * 2;
        ImGui::SetCursorPosX(ImGui::GetCursorPosX() + std::max(0.0f, (ImGui::GetContentRegionAvail().x - rowW) / 2));
        bool reserve = cfg.reserve;
        if (ImGui::Checkbox("Keep", &reserve)) {
            cfg.reserve = reserve;
            SaveConfig();
            g_driver.Post([i, reserve](Radio& r) { r.SetSlotReserve(i, reserve); });
        }
        if (ImGui::IsItemHovered())
            ImGui::SetTooltip("Keep this slot's virtual pad while its controller is off, so games keep its player number");
        ImGui::SameLine();
        if (ImGui::Button("Unplug")) Unplug(i);
    }
    ImGui::EndChild();
    if (ImGui::BeginDragDropTarget()) {
        if (const ImGuiPayload* pl = ImGui::AcceptDragDropPayload(kPayload)) {
            Mac m;
            memcpy(m.data(), pl->Data, m.size());
            DropOnSlot(i, m);
        }
        ImGui::EndDragDropTarget();
    }
    ImGui::PopStyleColor(2);
    ImGui::PopID();
}

void DrawSlots(const std::array<SlotView, kSlots>& sv, bool running) {
    const ImGuiStyle& st = ImGui::GetStyle();
    ImGui::SeparatorText("Virtual slots");
    const float width = ColumnWidth(), left = ColumnLeft(width);
    ImGui::SetCursorPosX(left);
    ImGui::AlignTextToFramePadding();
    ImGui::TextDisabled("Drag a controller onto a slot to plug it in, or from one slot to another to swap them.");
    std::string others;  // XInput players that are none of our slots (another driver's, say)
    for (int p = 0; p < int(XUSER_MAX_COUNT); ++p) {
        bool ours = false;
        for (int s = 0; s < kSlots; ++s) ours = ours || g_ui.slotPlayer[s] == p;
        if (g_ui.xinOn[p] && !ours) others += (others.empty() ? "" : ", ") + std::to_string(p + 1);
    }
    if (!others.empty()) {
        ImGui::SameLine();
        ImGui::TextDisabled("  Other XInput players: %s", others.c_str());
    }
    const char* rebuild = "Recreate pads in slot order";
    ImGui::SameLine();
    ImGui::SetCursorPosX(std::max(ImGui::GetCursorPosX(),
                                  left + width - ImGui::CalcTextSize(rebuild).x - st.FramePadding.x * 2));
    ImGui::BeginDisabled(!running || !g_config.bridge);
    if (ImGui::Button(rebuild)) g_driver.Post([](Radio& r) { r.RebuildPads(); });
    ImGui::EndDisabled();
    if (ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled))
        ImGui::SetTooltip("Each slot is one of Windows' virtual Xbox controllers. This removes them all and creates "
                          "them again in slot order, so player numbers follow the slots.");

    const float cw = (width - st.ItemSpacing.x * (kSlots - 1)) / kSlots;
    const float ch = st.WindowPadding.y * 2 + ImGui::GetTextLineHeightWithSpacing() +
                     SlotArtHeight(cw - st.WindowPadding.x * 2) + st.ItemSpacing.y + ImGui::GetFrameHeight();
    for (int i = 0; i < kSlots; ++i) {
        if (i)
            ImGui::SameLine();
        else
            ImGui::SetCursorPosX(left);
        DrawSlotCard(i, sv[size_t(i)], running, ImVec2(cw, ch));
    }
}

// ---- the controllers -------------------------------------------------------

// One cell of the controller grid: the controller as a large drawing in its
// colour, which you drag onto a slot, with its nickname and a Customize button
// under it. A remembered controller that is off is dimmed.
void DrawControllerCell(const Mac& m, const ControllerView* c, ImVec2 size) {
    const float u = U();
    const ImGuiStyle& st = ImGui::GetStyle();
    const bool live = c && c->haveInput;
    const PadState state = c ? FromGip(c->input, c->guide) : PadState{};
    const ImU32 color = ColorOf(m);
    ImGui::PushID(reinterpret_cast<const char*>(m.data()), reinterpret_cast<const char*>(m.data()) + m.size());
    ImGui::BeginChild("cell", size, ImGuiChildFlags_Borders,
                      ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoScrollWithMouse);
    // The drawing and the row under it, centred in the cell.
    const ImVec2 inner = ImGui::GetContentRegionAvail();
    const float rowH = ImGui::GetFrameHeight();
    const float w = std::max(80 * u, std::min({inner.x, (inner.y - rowH - st.ItemSpacing.y) * 1.5f, 420 * u}));
    const float h = w * 2 / 3;
    ImGui::SetCursorPos(ImVec2(ImGui::GetCursorPosX() + (inner.x - w) / 2,
                               ImGui::GetCursorPosY() + std::max(0.0f, (inner.y - h - st.ItemSpacing.y - rowH) / 2)));
    const ImVec2 p0 = ImGui::GetCursorScreenPos();
    ImGui::InvisibleButton("pad", ImVec2(w, h));
    const bool hovered = ImGui::IsItemHovered();
    if (ImGui::BeginDragDropSource()) {
        ImGui::SetDragDropPayload(kPayload, m.data(), m.size());
        DrawPad(state, 140 * u, live, color);
        ImGui::TextUnformatted(Title(m, c).c_str());
        ImGui::EndDragDropSource();
    }
    ImDrawList* dl = ImGui::GetWindowDrawList();
    if (hovered) {
        ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
        dl->AddRectFilled(ImVec2(p0.x - 6 * u, p0.y - 6 * u), ImVec2(p0.x + w + 6 * u, p0.y + h + 6 * u),
                          IM_COL32(255, 255, 255, 10), 10 * u);
        if (ImGui::IsItemHovered(ImGuiHoveredFlags_DelayNormal) && !ImGui::IsMouseDown(ImGuiMouseButton_Left))
            ImGui::SetTooltip("Drag onto a slot to plug it in");
    }
    DrawPadAt(dl, p0, state, w, live, color);

    std::string name;
    auto s = g_config.settings.find(m);
    if (s != g_config.settings.end()) name = s->second.name;
    if (!c) name = name.empty() ? "Off" : name + " (off)";
    const float bw = ImGui::CalcTextSize("Customize").x + st.FramePadding.x * 2;
    const float nw = name.empty() ? 0 : ImGui::CalcTextSize(name.c_str()).x + st.ItemSpacing.x;
    ImGui::SetCursorPosX(ImGui::GetCursorPosX() + std::max(0.0f, (inner.x - nw - bw) / 2));
    if (!name.empty()) {
        ImGui::AlignTextToFramePadding();
        if (c)
            ImGui::TextUnformatted(name.c_str());
        else
            ImGui::TextDisabled("%s", name.c_str());
        ImGui::SameLine();
    }
    if (ImGui::Button("Customize")) {
        g_ui.customize = m;
        g_ui.customizeOpen = true;
    }
    ImGui::EndChild();
    ImGui::PopID();
}

// An empty cell of the grid: a dashed outline.
void DrawEmptyCell(ImVec2 size) {
    const float u = U();
    const ImVec2 p = ImGui::GetCursorScreenPos();
    ImGui::Dummy(size);
    ImDrawList* dl = ImGui::GetWindowDrawList();
    DashedRect(dl, ImVec2(p.x + 1, p.y + 1), ImVec2(p.x + size.x - 1, p.y + size.y - 1), IM_COL32(58, 65, 76, 255), u,
               6 * u);
    DrawTextCentered(dl, p.x, size.x, p.y + size.y / 2 - ImGui::GetTextLineHeight() / 2, "No controller", kMuted);
}

// The controllers in a 2 x 2 grid (more rows if more are remembered), in the
// same column as the slots.
void DrawControllers(const std::vector<ControllerView>& cs, bool running) {
    ImGui::SeparatorText("Controllers");
    const float width = ColumnWidth(), left = ColumnLeft(width);
    ImGui::SetCursorPosX(left);
    if (!running)
        ImGui::TextDisabled("Start our driver to see controllers connect.");
    else if (cs.empty())
        ImGui::TextDisabled("No controllers connected. Turn one on, or press Pair to pair a new one.");
    else
        ImGui::TextDisabled("Drag a controller onto a slot. Customize names it, sets its colour and shows its details.");

    // Connected controllers first, then the ones we remember.
    std::vector<std::pair<Mac, const ControllerView*>> list;
    for (const auto& c : cs) list.push_back({c.addr, &c});
    for (const auto& kv : g_config.models) {
        bool connected = false;
        for (const auto& c : cs) connected = connected || c.addr == kv.first;
        if (!connected) list.push_back({kv.first, nullptr});
    }

    const ImGuiStyle& st = ImGui::GetStyle();
    const float gap = st.ItemSpacing.x;
    const size_t cells = std::max<size_t>(4, (list.size() + 1) / 2 * 2);
    const ImVec2 size((width - gap) / 2,
                      std::max(160 * U(), (ImGui::GetContentRegionAvail().y - st.ItemSpacing.y) / 2));
    for (size_t k = 0; k < cells; ++k) {
        if (k % 2)
            ImGui::SameLine(0, gap);
        else
            ImGui::SetCursorPosX(left);
        if (k < list.size())
            DrawControllerCell(list[k].first, list[k].second, size);
        else
            DrawEmptyCell(size);
    }
}

// ---- the Customize dialog --------------------------------------------------

// Body colours to pick from, close to the usual controller colours; any other
// through the picker. Controllers don't report their colour, so it is chosen
// here and kept by address.
struct Swatch {
    const char* name;
    uint32_t rgb;
};
const Swatch kSwatches[] = {{"Black", 0x2B2D31},  {"White", 0xE8EAEC}, {"Grey", 0x7D8288},   {"Blue", 0x2A6FC9},
                            {"Red", 0xC8302F},    {"Green", 0x3E9A55}, {"Yellow", 0xD8DC3A}, {"Pink", 0xE0659A},
                            {"Purple", 0x7A4BB0}, {"Orange", 0xE07A2A}};

ImVec4 Rgb(uint32_t rgb) {
    return ImVec4(float((rgb >> 16) & 0xFF) / 255.0f, float((rgb >> 8) & 0xFF) / 255.0f, float(rgb & 0xFF) / 255.0f, 1);
}

void SetColor(const Mac& m, bool chosen, uint32_t rgb) {
    if (chosen)
        g_config.colors[m] = rgb;
    else
        g_config.colors.erase(m);
    SaveConfig();
}

void DrawColorChoice(const Mac& m) {
    const float u = U(), sw = ImGui::GetFrameHeight();
    const auto it = g_config.colors.find(m);
    const bool chosen = it != g_config.colors.end();
    const uint32_t current = chosen ? it->second : 0;
    ImDrawList* dl = ImGui::GetWindowDrawList();
    auto ring = [&] {
        const ImVec2 a = ImGui::GetItemRectMin(), b = ImGui::GetItemRectMax();
        dl->AddRect(ImVec2(a.x - 3 * u, a.y - 3 * u), ImVec2(b.x + 3 * u, b.y + 3 * u), IM_COL32(240, 240, 240, 255),
                    5 * u, 0, 2 * u);
    };
    if (ImGui::Button("None")) SetColor(m, false, 0);
    if (!chosen) ring();
    bool preset = false;
    for (const Swatch& s : kSwatches) {
        ImGui::SameLine();
        if (ImGui::ColorButton(s.name, Rgb(s.rgb), ImGuiColorEditFlags_NoTooltip, ImVec2(sw, sw))) SetColor(m, true, s.rgb);
        if (ImGui::IsItemHovered()) ImGui::SetTooltip("%s", s.name);
        if (chosen && current == s.rgb) {
            ring();
            preset = true;
        }
    }
    ImGui::SameLine();
    const ImVec4 cur = Rgb(chosen ? current : 0x343A46);
    float rgb[3] = {cur.x, cur.y, cur.z};
    if (ImGui::ColorEdit3("Other", rgb, ImGuiColorEditFlags_NoInputs))
        SetColor(m, true,
                 (uint32_t(rgb[0] * 255 + 0.5f) << 16) | (uint32_t(rgb[1] * 255 + 0.5f) << 8) |
                     uint32_t(rgb[2] * 255 + 0.5f));
    if (chosen && !preset) ring();
    ImGui::TextDisabled("Controllers don't report their colour, so pick it here.");
}

// The General tab: nickname, rumble, LED, colour, then tests (or Forget for a
// controller that is off).
void DrawGeneral(const Mac& m, const ControllerView* c) {
    ControllerSettings s = g_config.settings[m];
    ImGui::TextUnformatted("Nickname");
    auto& buf = g_ui.nameEdits[m];
    if (buf[0] == 0 && !s.name.empty()) strncpy_s(buf.data(), buf.size(), s.name.c_str(), _TRUNCATE);
    ImGui::SetNextItemWidth(-1);
    if (ImGui::IsWindowAppearing()) ImGui::SetKeyboardFocusHere();
    if (ImGui::InputTextWithHint("##name", "Give it a name", buf.data(), buf.size())) {
        s.name = buf.data();
        ApplySettings(m, s);
    }
    bool rumble = s.rumble;
    if (ImGui::Checkbox("Pass game rumble on", &rumble)) {
        s.rumble = rumble;
        ApplySettings(m, s);
    }
    int led = s.ledBrightness;
    ImGui::SetNextItemWidth(-1);
    if (ImGui::SliderInt("##led", &led, 0, 50, "Xbox button light %d")) {
        s.ledBrightness = uint8_t(led);
        ApplySettings(m, s);
    }
    ImGui::SeparatorText("Colour");
    DrawColorChoice(m);

    if (c) {
        ImGui::SeparatorText("Tests");
        const uint8_t wcid = c->wcid;
        ImGui::BeginDisabled(!c->identified || c->testRunning);
        if (ImGui::Button("Rumble test")) g_driver.Post([wcid](Radio& r) { r.StartRumbleTest(wcid, RumbleTest::kShort); });
        ImGui::SameLine();
        if (ImGui::Button("Triggers")) g_driver.Post([wcid](Radio& r) { r.StartRumbleTest(wcid, RumbleTest::kTriggers); });
        ImGui::SameLine();
        if (ImGui::Button("Motor check")) g_driver.Post([wcid](Radio& r) { r.StartRumbleTest(wcid, RumbleTest::kCheck); });
        ImGui::EndDisabled();
        if (ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled))
            ImGui::SetTooltip("Hold both triggers part-way. The verdict appears in the log.");
        ImGui::SameLine();
        if (ImGui::Button("Power off")) g_driver.Post([wcid](Radio& r) { r.PowerOff(wcid); });
    } else {
        ImGui::Spacing();
        if (ImGui::Button("Forget this controller")) {
            g_ui.forget = m;
            g_ui.forgetPending = true;
            ImGui::CloseCurrentPopup();
        }
        if (ImGui::IsItemHovered()) ImGui::SetTooltip("Removes its nickname and settings, and takes it out of its slot");
    }
}

// A stick's travel seen from above: the deadzone (red), the outer deadzone
// (amber ring), where the stick is (grey dot) and what games get (green dot).
void DrawStickPlot(int16_t x, int16_t y, int inner, int outer, float size, bool live) {
    const float u = U();
    const ImVec2 p = ImGui::GetCursorScreenPos();
    ImGui::Dummy(ImVec2(size, size));
    ImDrawList* dl = ImGui::GetWindowDrawList();
    const ImVec2 c(p.x + size / 2, p.y + size / 2);
    const float r = size / 2 - 8 * u;
    const ImU32 grid = IM_COL32(42, 47, 56, 255);
    dl->AddRectFilled(p, ImVec2(p.x + size, p.y + size), IM_COL32(15, 17, 20, 255), 8 * u);
    dl->AddLine(ImVec2(c.x - r, c.y), ImVec2(c.x + r, c.y), grid, u);
    dl->AddLine(ImVec2(c.x, c.y - r), ImVec2(c.x, c.y + r), grid, u);
    dl->AddCircle(c, r, IM_COL32(78, 86, 100, 255), 64, 1.5f * u);
    if (outer) dl->AddCircle(c, r * (1 - float(outer) / 100), IM_COL32(220, 170, 60, 220), 64, 2 * u);
    if (inner) {
        dl->AddCircleFilled(c, r * float(inner) / 100, IM_COL32(226, 80, 64, 70), 48);
        dl->AddCircle(c, r * float(inner) / 100, IM_COL32(226, 80, 64, 220), 48, 1.5f * u);
    }
    if (!live) return;
    int16_t ox = x, oy = y;
    ApplyStickDeadzone(&ox, &oy, inner, outer);
    auto at = [&](int16_t sx, int16_t sy) {  // up is positive; kept inside the box
        const float lim = size / 2 - 4 * u;
        return ImVec2(c.x + std::clamp(float(sx) / 32767 * r, -lim, lim), c.y - std::clamp(float(sy) / 32767 * r, -lim, lim));
    };
    dl->AddCircleFilled(at(x, y), 5 * u, IM_COL32(150, 160, 172, 255), 16);
    dl->AddCircleFilled(at(ox, oy), 4 * u, kLive, 16);
}

// A trigger's travel left to right: the deadzone (red) and outer deadzone
// (amber), how far it is pulled (grey, top) and what games get (green, below).
void DrawTriggerBar(uint16_t v, int inner, int outer, float w, bool live) {
    const float u = U(), h = 22 * u;
    const ImVec2 p = ImGui::GetCursorScreenPos();
    ImGui::Dummy(ImVec2(w, h));
    ImDrawList* dl = ImGui::GetWindowDrawList();
    dl->AddRectFilled(p, ImVec2(p.x + w, p.y + h), IM_COL32(15, 17, 20, 255), 4 * u);
    if (inner) dl->AddRectFilled(p, ImVec2(p.x + w * float(inner) / 100, p.y + h), IM_COL32(226, 80, 64, 70), 4 * u);
    if (outer)
        dl->AddRectFilled(ImVec2(p.x + w * (1 - float(outer) / 100), p.y), ImVec2(p.x + w, p.y + h),
                          IM_COL32(220, 170, 60, 70), 4 * u);
    if (live) {
        const float raw = float(v) / 1023, out = float(ApplyTriggerDeadzone(v, inner, outer)) / 1023;
        if (raw > 0)
            dl->AddRectFilled(ImVec2(p.x + 2 * u, p.y + 3 * u), ImVec2(p.x + 2 * u + (w - 4 * u) * raw, p.y + h / 2 - u),
                              IM_COL32(150, 160, 172, 255), 2 * u);
        if (out > 0)
            dl->AddRectFilled(ImVec2(p.x + 2 * u, p.y + h / 2 + u), ImVec2(p.x + 2 * u + (w - 4 * u) * out, p.y + h - 3 * u),
                              kLive, 2 * u);
    }
    dl->AddRect(p, ImVec2(p.x + w, p.y + h), IM_COL32(58, 65, 76, 255), 4 * u, 0, u);
}

// The Deadzones tab. The driver applies them before the virtual pad, so every
// game gets them; the controller's own drawing still shows it as it is.
void DrawDeadzones(const Mac& m, const ControllerView* c) {
    ControllerSettings s = g_config.settings[m];
    const bool live = c && c->haveInput;
    const PadState raw = c ? FromGip(c->input, false) : PadState{};
    const ImGuiStyle& st = ImGui::GetStyle();
    const float gap = st.ItemSpacing.x * 3;
    const float colW = (ImGui::GetContentRegionAvail().x - gap) / 2, plot = std::min(colW, 190 * U());
    bool changed = false;
    auto slider = [&](const char* id, uint8_t* v, const char* fmt) {
        int x = *v;
        ImGui::SetNextItemWidth(colW);
        if (ImGui::SliderInt(id, &x, 0, 50, fmt)) {
            *v = uint8_t(x);
            changed = true;
        }
    };
    for (int k = 0; k < 2; ++k) {
        if (k) ImGui::SameLine(0, gap);
        ImGui::BeginGroup();
        ImGui::PushID(k);
        ImGui::TextUnformatted(k ? "Right stick" : "Left stick");
        ImGui::SetCursorPosX(ImGui::GetCursorPosX() + (colW - plot) / 2);
        DrawStickPlot(k ? raw.rx : raw.lx, k ? raw.ry : raw.ly, s.stickInner[k], s.stickOuter[k], plot, live);
        slider("##inner", &s.stickInner[k], "Deadzone %d%%");
        slider("##outer", &s.stickOuter[k], "Outer deadzone %d%%");
        ImGui::PopID();
        ImGui::EndGroup();
    }
    ImGui::Spacing();
    for (int k = 0; k < 2; ++k) {
        if (k) ImGui::SameLine(0, gap);
        ImGui::BeginGroup();
        ImGui::PushID(10 + k);
        ImGui::TextUnformatted(k ? "Right trigger" : "Left trigger");
        DrawTriggerBar(k ? raw.rt : raw.lt, s.triggerInner[k], s.triggerOuter[k], colW, live);
        slider("##inner", &s.triggerInner[k], "Deadzone %d%%");
        slider("##outer", &s.triggerOuter[k], "Outer deadzone %d%%");
        ImGui::PopID();
        ImGui::EndGroup();
    }
    ImGui::Spacing();
    if (ImGui::Button("No deadzones")) {
        for (int k = 0; k < 2; ++k) s.stickInner[k] = s.stickOuter[k] = s.triggerInner[k] = s.triggerOuter[k] = 0;
        changed = true;
    }
    ImGui::SameLine();
    ImGui::AlignTextToFramePadding();
    ImGui::TextDisabled("Grey is the controller as it is; green is what games get.");
    ImGui::PushStyleColor(ImGuiCol_Text, ImGui::GetStyleColorVec4(ImGuiCol_TextDisabled));
    ImGui::TextWrapped("The deadzone ignores small movements near rest, such as stick drift. The outer deadzone gives "
                       "full output before the end of travel, for a stick or trigger that no longer reaches it. Many "
                       "games add a deadzone of their own on top.");
    ImGui::PopStyleColor();
    if (changed) ApplySettings(m, s);
}

// The Details tab.
void DrawFacts(const Mac& m, const ControllerView* c) {
    if (!ImGui::BeginTable("facts", 2)) return;
    ImGui::TableSetupColumn("k", ImGuiTableColumnFlags_WidthFixed);
    ImGui::TableSetupColumn("v", ImGuiTableColumnFlags_WidthStretch);
    auto row = [](const char* k, const std::string& v) {
        ImGui::TableNextColumn();
        ImGui::TextDisabled("%s", k);
        ImGui::TableNextColumn();
        ImGui::TextUnformatted(v.c_str());
    };
    char b[96];
    std::string model = ModelOf(m, c);
    row("Model", model.empty() ? "not known yet" : model);
    if (c && c->pid) {
        snprintf(b, sizeof b, "%04X:%04X", c->vid, c->pid);
        row("USB ID", b);
        snprintf(b, sizeof b, "%u.%u.%u.%u", c->fw[0], c->fw[1], c->fw[2], c->fw[3]);
        row("Firmware", b);
    }
    if (c && !c->serial.empty()) row("Serial number", c->serial);
    row("Address", MacText(m.data()));
    const int slot = SlotOf(m);
    snprintf(b, sizeof b, "Slot %d", slot + 1);
    row("Slot", slot >= 0 ? std::string(b) : "none (drag it onto one)");
    if (c) {
        snprintf(b, sizeof b, "wcid %u, for %s%s", c->wcid, Duration(GetTickCount64() - c->connectedAt).c_str(),
                 c->identified ? "" : ", identifying");
        row("Connected", b);
    } else {
        row("Connected", "no: it connects by itself when you turn it on");
    }
    ImGui::EndTable();
}

void DrawCustomize(const std::vector<ControllerView>& cs) {
    if (g_ui.customizeOpen) {
        ImGui::OpenPopup("###customize");
        g_ui.customizeOpen = false;
    }
    const Mac m = g_ui.customize;
    const ControllerView* c = nullptr;
    for (const auto& x : cs)
        if (x.addr == m) c = &x;
    const float u = U();
    const ImGuiViewport* vp = ImGui::GetMainViewport();
    ImGui::SetNextWindowPos(vp->GetCenter(), ImGuiCond_Appearing, ImVec2(0.5f, 0.5f));
    ImGui::SetNextWindowSize(ImVec2(std::min(880 * u, vp->WorkSize.x - 40 * u), 0));  // height fits the contents
    const std::string title = "Customize: " + Title(m, c) + "###customize";
    bool open = true;
    if (!ImGui::BeginPopupModal(title.c_str(), &open, ImGuiWindowFlags_NoSavedSettings)) return;

    const float drawW = 320 * u;
    if (ImGui::BeginTable("customize", 2)) {
        ImGui::TableSetupColumn("pad", ImGuiTableColumnFlags_WidthFixed, drawW);
        ImGui::TableSetupColumn("info", ImGuiTableColumnFlags_WidthStretch);
        ImGui::TableNextColumn();
        const PadState p = c ? FromGip(c->input, c->guide) : PadState{};
        DrawPad(p, drawW, c && c->haveInput, ColorOf(m));
        if (c && c->status >= 0) {
            static const char* kType[] = {"no batteries", "AA batteries", "battery kit", "unknown battery"};
            static const char* kLevel[] = {"critical", "low", "medium", "full"};
            const int level = c->status & 3;
            char label[64];
            snprintf(label, sizeof label, "%s: %s", kType[(c->status >> 2) & 3], kLevel[level]);
            ImGui::PushStyleColor(ImGuiCol_PlotHistogram,
                                  level == 0 ? ImVec4(0.9f, 0.3f, 0.25f, 1) : ImVec4(0.35f, 0.75f, 0.4f, 1));
            ImGui::ProgressBar(float(level + 1) / 4.0f, ImVec2(-1, 0), label);
            ImGui::PopStyleColor();
        } else if (c) {
            ImGui::TextDisabled("Battery: no report yet");
        }
        if (c) {
            ImGui::Text("LT %4u   RT %4u", p.lt, p.rt);
            ImGui::Text("L (%6d, %6d)   R (%6d, %6d)", p.lx, p.ly, p.rx, p.ry);
            ImGui::TextDisabled("%d input reports", c->inputs);
        }

        ImGui::TableNextColumn();
        if (ImGui::BeginTabBar("tabs")) {
            if (ImGui::BeginTabItem("General")) {
                DrawGeneral(m, c);
                ImGui::EndTabItem();
            }
            if (ImGui::BeginTabItem("Deadzones")) {
                DrawDeadzones(m, c);
                ImGui::EndTabItem();
            }
            if (ImGui::BeginTabItem("Details")) {
                DrawFacts(m, c);
                ImGui::EndTabItem();
            }
            ImGui::EndTabBar();
        }
        ImGui::EndTable();
    }
    ImGui::Separator();
    const float bw = ImGui::CalcTextSize("Done").x + ImGui::GetStyle().FramePadding.x * 2;
    ImGui::SetCursorPosX(ImGui::GetCursorPosX() + std::max(0.0f, ImGui::GetContentRegionAvail().x - bw));
    if (ImGui::Button("Done") || ImGui::IsKeyPressed(ImGuiKey_Escape)) ImGui::CloseCurrentPopup();
    ImGui::EndPopup();
}

// ---- the top bar and the whole window --------------------------------------

void DrawTopBar(const RadioView& rv, bool running) {
    AdapterStatus a;
    {
        std::lock_guard<std::mutex> lock(g_adapterMu);
        a = g_adapter;
    }
    const DriverHost::State st = g_driver.state();
    const bool busy = g_toolBusy.load(), stopped = st == DriverHost::State::kStopped;
    const ImVec4 warn(1, 0.6f, 0.4f, 1);
    const ImGuiStyle& style = ImGui::GetStyle();
    const float labelW = style.WindowPadding.x + ImGui::CalcTextSize("Our driver").x + style.ItemSpacing.x * 2;

    ImGui::AlignTextToFramePadding();
    ImGui::TextDisabled("Adapter");
    ImGui::SameLine(labelW);
    if (!a.known)
        ImGui::TextDisabled("checking...");
    else if (!a.present)
        ImGui::TextColored(warn, "not plugged in (045E:02E6)");
    else
        ImGui::Text("%s, running: %s", a.mode.c_str(), a.running.c_str());
    ImGui::SameLine();
    ImGui::BeginDisabled(busy);
    if (ImGui::Button("Refresh")) GipbindAsync(L"");
    ImGui::EndDisabled();
    ImGui::SameLine();
    ImGui::BeginDisabled(busy || !stopped || !a.present);
    if (ImGui::Button("Use our driver (WinUSB)")) GipbindAsync(L"winusb");
    ImGui::SameLine();
    if (ImGui::Button("Back to Microsoft's driver")) GipbindAsync(L"microsoft");
    ImGui::EndDisabled();
    if (busy) {
        ImGui::SameLine();
        ImGui::TextDisabled("gipbind is working...");
    }
    const char* logLabel = g_ui.logOpen ? "Hide log" : "Show log";
    const float bw = ImGui::CalcTextSize(logLabel).x + style.FramePadding.x * 2;
    ImGui::SameLine();
    ImGui::SetCursorPosX(ImGui::GetCursorPosX() + std::max(0.0f, ImGui::GetContentRegionAvail().x - bw));
    if (ImGui::Button(logLabel)) g_ui.logOpen = !g_ui.logOpen;

    ImGui::AlignTextToFramePadding();
    ImGui::TextDisabled("Our driver");
    ImGui::SameLine(labelW);
    const char* state = st == DriverHost::State::kRunning    ? "running"
                        : st == DriverHost::State::kStarting ? "starting..."
                        : st == DriverHost::State::kStopping ? "stopping..."
                                                             : "stopped";
    ImGui::Text("%s", state);
    std::string err = g_driver.error();
    if (stopped && !err.empty()) {
        ImGui::SameLine();
        ImGui::TextColored(warn, "%s", err.c_str());
    }
    ImGui::SameLine();
    ImGui::BeginDisabled(!stopped || busy || !a.onWinUsb);
    if (ImGui::Button("Start")) {
        DriverHost::Options o;
        o.bridge = g_config.bridge;
        o.autoAssign = g_config.autoAssign;
        o.slots = g_config.slots;
        o.settings = g_config.settings;
        g_driver.Start(o);
    }
    ImGui::EndDisabled();
    if (stopped && a.known && a.present && !a.onWinUsb) {
        ImGui::SameLine();
        ImGui::TextDisabled("(switch the adapter to WinUSB first)");
    }
    ImGui::SameLine();
    ImGui::BeginDisabled(st != DriverHost::State::kRunning);
    if (ImGui::Button("Stop")) g_driver.RequestStop(false);
    ImGui::SameLine();
    if (ImGui::Button("Stop and turn controllers off")) g_driver.RequestStop(true);
    ImGui::SameLine();
    if (ImGui::Button(rv.pairing ? "Pairing..." : "Pair (60 s)")) g_driver.Post([](Radio& r) { r.TogglePairing(true); });
    ImGui::EndDisabled();
    if (running && rv.pairing) {
        ImGui::SameLine();
        ImGui::TextColored(ImVec4(0.5f, 0.85f, 1, 1), "pairing, %d s left", rv.pairingSecondsLeft);
    }
    if (running && g_driver.BusyMs() > 1000) {  // the window shows its last copy meanwhile
        ImGui::SameLine();
        const char* call = g_padCall.load();
        if (call)
            ImGui::TextColored(warn, "driver stuck for %llu s: Windows' %s has not returned", g_driver.BusyMs() / 1000,
                               call);
        else
            ImGui::TextColored(warn, "driver busy for %llu s (see the log)", g_driver.BusyMs() / 1000);
        if (ImGui::IsItemHovered())
            ImGui::SetTooltip("The window keeps working meanwhile. If it never recovers, close gipui and start it "
                              "again; closing won't wait for the stuck call.");
    }

    if (ImGui::Checkbox("Virtual pads (games see the controllers)", &g_config.bridge)) {
        SaveConfig();
        bool on = g_config.bridge;
        g_driver.Post([on](Radio& r) { r.SetBridge(on); });
    }
    ImGui::SameLine();
    if (ImGui::Checkbox("Give new controllers the first free slot", &g_config.autoAssign)) {
        SaveConfig();
        bool on = g_config.autoAssign;
        g_driver.Post([on](Radio& r) { r.SetAutoAssign(on); });
    }
    if (running) {
        ImGui::SameLine();
        ImGui::AlignTextToFramePadding();
        ImGui::TextDisabled("Radio: channel %u, %s, %d associations, %d GIP sent, %d game rumbles", rv.channel,
                            MacText(rv.addr.data()).c_str(), rv.associations, rv.gipSent, rv.rumblesForwarded);
    }
}

void DrawUi() {
    RadioView rv;
    std::vector<ControllerView> cs;
    std::array<SlotView, kSlots> sv = {};
    bool running = g_driver.Snapshot(&rv, &cs, &sv);
    if (running) {
        // Remember models and the slots auto-assign filled in.
        bool changed = false;
        for (const auto& c : cs)
            if (c.pid && g_config.models[c.addr] != ModelName(c.vid, c.pid)) {
                g_config.models[c.addr] = ModelName(c.vid, c.pid);
                changed = true;
            }
        for (int i = 0; i < kSlots; ++i) {
            Slot& cfg = g_config.slots[size_t(i)];
            if (cfg.assigned != sv[size_t(i)].assigned || (cfg.assigned && cfg.addr != sv[size_t(i)].addr)) {
                cfg.assigned = sv[size_t(i)].assigned;
                cfg.addr = sv[size_t(i)].addr;
                changed = true;
            }
        }
        if (changed) SaveConfig();
    }
    PollXInput();
    MatchPlayers(sv, running);

    const ImGuiViewport* vp = ImGui::GetMainViewport();
    ImGui::SetNextWindowPos(vp->WorkPos);
    ImGui::SetNextWindowSize(vp->WorkSize);
    ImGui::Begin("main", nullptr,
                 ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoSavedSettings |
                     ImGuiWindowFlags_NoBringToFrontOnFocus | ImGuiWindowFlags_NoScrollbar |
                     ImGuiWindowFlags_NoScrollWithMouse);
    DrawTopBar(rv, running);
    DrawSlots(sv, running);

    // The controllers take the rest. Only they scroll, and only when more are
    // remembered than fit.
    const float bodyH = std::max(120 * U(), ImGui::GetContentRegionAvail().y - ImGui::GetTextLineHeightWithSpacing());
    ImGui::BeginChild("controllers", ImVec2(0, bodyH));
    DrawControllers(cs, running);
    ImGui::EndChild();
    if (!g_ui.log.empty()) ImGui::TextDisabled("%s", g_ui.log.back().c_str());
    DrawCustomize(cs);
    ImGui::End();

    if (g_ui.forgetPending) {
        g_ui.forgetPending = false;
        const Mac m = g_ui.forget;
        int s = SlotOf(m);
        if (s >= 0) Unplug(s);
        g_config.models.erase(m);
        g_config.settings.erase(m);
        g_config.colors.erase(m);
        g_ui.nameEdits.erase(m);
        SaveConfig();
    }
}

// ---------------------------------------------------------------------------
// The log window: everything the driver and gipbind print, in a window of its
// own so the main window fits without scrolling
// ---------------------------------------------------------------------------

void DrawLogWindow() {
    const ImGuiViewport* vp = ImGui::GetMainViewport();
    ImGui::SetNextWindowPos(vp->WorkPos);
    ImGui::SetNextWindowSize(vp->WorkSize);
    ImGui::Begin("log", nullptr,
                 ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoSavedSettings |
                     ImGuiWindowFlags_NoBringToFrontOnFocus);
    static std::vector<int> shown;
    shown.clear();
    for (size_t i = 0; i < g_ui.log.size(); ++i)
        if (ContainsNoCase(g_ui.log[i], g_ui.logFilter)) shown.push_back(int(i));
    if (ImGui::Button("Clear")) {
        g_ui.log.clear();
        shown.clear();
    }
    ImGui::SameLine();
    if (ImGui::Button(g_ui.logFilter[0] ? "Copy shown###copy" : "Copy all###copy")) {
        std::string all;
        for (int i : shown) all += g_ui.log[size_t(i)] + "\n";
        ImGui::SetClipboardText(all.c_str());
    }
    ImGui::SameLine();
    bool jump = false;
    if (ImGui::Checkbox("Follow", &g_ui.logFollow) && g_ui.logFollow) jump = true;
    if (ImGui::IsItemHovered()) ImGui::SetTooltip("Keep the newest line in view while you are at the bottom");
    ImGui::SameLine();
    ImGui::SetNextItemWidth(260 * U());
    ImGui::InputTextWithHint("##filter", "Filter", g_ui.logFilter, sizeof g_ui.logFilter);
    ImGui::SameLine();
    ImGui::TextDisabled("%zu of %zu lines", shown.size(), g_ui.log.size());

    ImGui::BeginChild("lines", ImVec2(0, 0), ImGuiChildFlags_Borders, ImGuiWindowFlags_HorizontalScrollbar);
    const bool atBottom = ImGui::GetScrollY() >= ImGui::GetScrollMaxY() - 1.0f;
    ImGuiListClipper clip;
    clip.Begin(int(shown.size()));
    while (clip.Step())
        for (int r = clip.DisplayStart; r < clip.DisplayEnd; ++r) {
            const std::string& l = g_ui.log[size_t(shown[size_t(r)])];
            const bool bad = ContainsNoCase(l, "error") || ContainsNoCase(l, "fail");
            if (bad) ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(1, 0.55f, 0.45f, 1));
            ImGui::TextUnformatted(l.c_str());
            if (bad) ImGui::PopStyleColor();
        }
    if (g_ui.logFollow && (atBottom || jump)) ImGui::SetScrollHereY(1.0f);
    ImGui::EndChild();
    ImGui::End();
}

// ---------------------------------------------------------------------------
// Windows and Direct3D 11: one device, and a swap chain and an ImGui context
// for each window (the main window and the log window)
// ---------------------------------------------------------------------------

ID3D11Device* g_device = nullptr;
ID3D11DeviceContext* g_context = nullptr;

struct Surface {
    HWND hwnd = nullptr;
    IDXGISwapChain* swap = nullptr;
    ID3D11RenderTargetView* rtv = nullptr;
    ImGuiContext* ctx = nullptr;
    UINT resizeW = 0, resizeH = 0;
};

Surface g_main, g_logWin;

DXGI_SWAP_CHAIN_DESC SwapDesc(HWND hwnd) {
    DXGI_SWAP_CHAIN_DESC sd = {};
    sd.BufferCount = 2;
    sd.BufferDesc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    sd.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
    sd.OutputWindow = hwnd;
    sd.SampleDesc.Count = 1;
    sd.Windowed = TRUE;
    sd.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
    return sd;
}

void CreateRenderTarget(Surface& s) {
    ID3D11Texture2D* back = nullptr;
    s.swap->GetBuffer(0, IID_PPV_ARGS(&back));
    g_device->CreateRenderTargetView(back, nullptr, &s.rtv);
    back->Release();
}

void CleanupRenderTarget(Surface& s) {
    if (s.rtv) s.rtv->Release();
    s.rtv = nullptr;
}

void ReleaseSurface(Surface& s) {
    CleanupRenderTarget(s);
    if (s.swap) s.swap->Release();
    s.swap = nullptr;
}

// The device, with the main window's swap chain.
bool CreateDevice(HWND hwnd) {
    DXGI_SWAP_CHAIN_DESC sd = SwapDesc(hwnd);
    const D3D_FEATURE_LEVEL levels[] = {D3D_FEATURE_LEVEL_11_0, D3D_FEATURE_LEVEL_10_0};
    D3D_FEATURE_LEVEL got;
    HRESULT hr = D3D11CreateDeviceAndSwapChain(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, 0, levels, 2,
                                               D3D11_SDK_VERSION, &sd, &g_main.swap, &g_device, &got, &g_context);
    if (hr == DXGI_ERROR_UNSUPPORTED)  // no GPU: software rendering
        hr = D3D11CreateDeviceAndSwapChain(nullptr, D3D_DRIVER_TYPE_WARP, nullptr, 0, levels, 2, D3D11_SDK_VERSION, &sd,
                                           &g_main.swap, &g_device, &got, &g_context);
    if (FAILED(hr)) return false;
    CreateRenderTarget(g_main);
    return true;
}

// Another window's swap chain, on the same device.
bool CreateSwapChain(Surface& s) {
    IDXGIDevice* dev = nullptr;
    IDXGIAdapter* adapter = nullptr;
    IDXGIFactory* factory = nullptr;
    HRESULT hr = g_device->QueryInterface(IID_PPV_ARGS(&dev));
    if (SUCCEEDED(hr)) hr = dev->GetAdapter(&adapter);
    if (SUCCEEDED(hr)) hr = adapter->GetParent(IID_PPV_ARGS(&factory));
    if (SUCCEEDED(hr)) {
        DXGI_SWAP_CHAIN_DESC sd = SwapDesc(s.hwnd);
        hr = factory->CreateSwapChain(g_device, &sd, &s.swap);
    }
    if (factory) factory->Release();
    if (adapter) adapter->Release();
    if (dev) dev->Release();
    if (FAILED(hr)) return false;
    CreateRenderTarget(s);
    return true;
}

void SetupStyle(float scale) {
    ImGuiStyle& style = ImGui::GetStyle();
    ImGui::StyleColorsDark();
    style.WindowRounding = 0;
    style.ChildRounding = 6;
    style.FrameRounding = 4;
    style.GrabRounding = 4;
    style.ItemSpacing = ImVec2(8, 6);
    style.FramePadding = ImVec2(8, 4);
    ImVec4* c = style.Colors;
    c[ImGuiCol_WindowBg] = ImVec4(0.09f, 0.10f, 0.12f, 1);
    c[ImGuiCol_ChildBg] = ImVec4(0.12f, 0.13f, 0.16f, 1);
    c[ImGuiCol_Button] = ImVec4(0.20f, 0.36f, 0.27f, 1);
    c[ImGuiCol_ButtonHovered] = ImVec4(0.26f, 0.48f, 0.35f, 1);
    c[ImGuiCol_ButtonActive] = ImVec4(0.30f, 0.56f, 0.40f, 1);
    c[ImGuiCol_CheckMark] = ImVec4(0.45f, 0.85f, 0.55f, 1);
    c[ImGuiCol_SliderGrab] = ImVec4(0.40f, 0.75f, 0.50f, 1);
    c[ImGuiCol_DragDropTarget] = ImVec4(0.47f, 0.78f, 1.0f, 1);
    style.ScaleAllSizes(scale);
    style.FontScaleDpi = scale;
}

// A window's ImGui context, left current.
ImGuiContext* CreateUiContext(HWND hwnd) {
    ImGuiContext* ctx = ImGui::CreateContext();
    ImGui::SetCurrentContext(ctx);
    ImGuiIO& io = ImGui::GetIO();
    io.IniFilename = nullptr;
    io.ConfigFlags |= ImGuiConfigFlags_NavEnableKeyboard;
    if (GetFileAttributesW(L"C:\\Windows\\Fonts\\segoeui.ttf") != INVALID_FILE_ATTRIBUTES)
        io.Fonts->AddFontFromFileTTF("C:\\Windows\\Fonts\\segoeui.ttf", 17.0f);
    SetupStyle(ImGui_ImplWin32_GetDpiScaleForHwnd(hwnd));
    ImGui_ImplWin32_Init(hwnd);
    ImGui_ImplDX11_Init(g_device, g_context);
    return ctx;
}

void DestroyUiContext(Surface& s) {
    if (!s.ctx) return;
    ImGui::SetCurrentContext(s.ctx);
    ImGui_ImplDX11_Shutdown();
    ImGui_ImplWin32_Shutdown();
    ImGui::DestroyContext(s.ctx);
    s.ctx = nullptr;
}

// Hands a window's messages to its own ImGui context.
bool UiHandles(Surface& s, HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    if (!s.ctx) return false;
    ImGuiContext* prev = ImGui::GetCurrentContext();
    ImGui::SetCurrentContext(s.ctx);
    LRESULT r = ImGui_ImplWin32_WndProcHandler(hwnd, msg, wParam, lParam);
    ImGui::SetCurrentContext(prev);
    return r != 0;
}

LRESULT WINAPI WndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    if (UiHandles(g_main, hwnd, msg, wParam, lParam)) return true;
    switch (msg) {
    case WM_SIZE:
        if (wParam != SIZE_MINIMIZED) {
            g_main.resizeW = LOWORD(lParam);
            g_main.resizeH = HIWORD(lParam);
        }
        return 0;
    case WM_SYSCOMMAND:
        if ((wParam & 0xfff0) == SC_KEYMENU) return 0;  // no ALT menu
        break;
    case WM_DESTROY:
        PostQuitMessage(0);
        return 0;
    }
    return DefWindowProcW(hwnd, msg, wParam, lParam);
}

LRESULT WINAPI LogWndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    if (UiHandles(g_logWin, hwnd, msg, wParam, lParam)) return true;
    switch (msg) {
    case WM_SIZE:
        if (wParam != SIZE_MINIMIZED) {
            g_logWin.resizeW = LOWORD(lParam);
            g_logWin.resizeH = HIWORD(lParam);
        }
        return 0;
    case WM_SYSCOMMAND:
        if ((wParam & 0xfff0) == SC_KEYMENU) return 0;
        break;
    case WM_CLOSE:  // closing only hides it; Show log brings it back
        g_ui.logOpen = false;
        ShowWindow(hwnd, SW_HIDE);
        return 0;
    }
    return DefWindowProcW(hwnd, msg, wParam, lParam);
}

// Creates the log window the first time, near the main window's right edge.
bool ShowLogWindow(HINSTANCE inst) {
    if (!g_logWin.hwnd) {
        RECT mr;
        GetWindowRect(g_main.hwnd, &mr);
        MONITORINFO mi = {sizeof mi};
        GetMonitorInfoW(MonitorFromWindow(g_main.hwnd, MONITOR_DEFAULTTONEAREST), &mi);
        const RECT& wa = mi.rcWork;
        float scale = ImGui_ImplWin32_GetDpiScaleForHwnd(g_main.hwnd);
        int w = std::min(int(900 * scale), int(wa.right - wa.left));
        int h = std::min(int(640 * scale), int(wa.bottom - wa.top));
        int x = std::clamp(int(mr.right) - w - int(40 * scale), int(wa.left), int(wa.right) - w);
        int y = std::clamp(int(mr.top) + int(80 * scale), int(wa.top), int(wa.bottom) - h);
        g_logWin.hwnd = CreateWindowW(L"gipui-log", L"Log - Xbox Controller Custom", WS_OVERLAPPEDWINDOW, x, y, w, h,
                                      nullptr, nullptr, inst, nullptr);
        if (!g_logWin.hwnd) return false;
        if (!CreateSwapChain(g_logWin)) {
            DestroyWindow(g_logWin.hwnd);
            g_logWin.hwnd = nullptr;
            return false;
        }
        ImGuiContext* prev = ImGui::GetCurrentContext();
        g_logWin.ctx = CreateUiContext(g_logWin.hwnd);
        ImGui::SetCurrentContext(prev);
    }
    ShowWindow(g_logWin.hwnd, SW_SHOWNORMAL);
    return true;
}

void RenderSurface(Surface& s, void (*draw)(), UINT syncInterval) {
    ImGui::SetCurrentContext(s.ctx);
    if (s.resizeW) {
        CleanupRenderTarget(s);
        s.swap->ResizeBuffers(0, s.resizeW, s.resizeH, DXGI_FORMAT_UNKNOWN, 0);
        s.resizeW = s.resizeH = 0;
        CreateRenderTarget(s);
    }
    ImGui_ImplDX11_NewFrame();
    ImGui_ImplWin32_NewFrame();
    ImGui::NewFrame();
    draw();
    ImGui::Render();
    const float clear[4] = {0.09f, 0.10f, 0.12f, 1.0f};
    g_context->OMSetRenderTargets(1, &s.rtv, nullptr);
    g_context->ClearRenderTargetView(s.rtv, clear);
    ImGui_ImplDX11_RenderDrawData(ImGui::GetDrawData());
    s.swap->Present(syncInterval, 0);
}

}  // namespace

int WINAPI wWinMain(HINSTANCE inst, HINSTANCE, PWSTR, int show) {
    g_log.Start();
    printf("gipui: elevated=%s\n", gip::IsElevated() ? "yes" : "no");
    LoadConfig();

    ImGui_ImplWin32_EnableDpiAwareness();
    WNDCLASSEXW wc = {sizeof wc, CS_CLASSDC, WndProc, 0, 0, inst, nullptr, LoadCursor(nullptr, IDC_ARROW), nullptr,
                      nullptr, L"gipui", nullptr};
    RegisterClassExW(&wc);
    WNDCLASSEXW lc = wc;
    lc.lpfnWndProc = LogWndProc;
    lc.lpszClassName = L"gipui-log";
    RegisterClassExW(&lc);
    HWND hwnd = CreateWindowW(L"gipui", L"Xbox Controller Custom - adapter driver", WS_OVERLAPPEDWINDOW, 80, 60, 1600,
                              1000, nullptr, nullptr, inst, nullptr);
    g_main.hwnd = hwnd;
    if (!CreateDevice(hwnd)) {
        MessageBoxW(nullptr, L"Direct3D 11 could not start.", L"gipui", MB_ICONERROR);
        return 1;
    }
    {  // 1600 x 1000 at 100%, scaled, but never bigger than the screen's work area
        float scale = ImGui_ImplWin32_GetDpiScaleForHwnd(hwnd);
        MONITORINFO mi = {sizeof mi};
        GetMonitorInfoW(MonitorFromWindow(hwnd, MONITOR_DEFAULTTONEAREST), &mi);
        const RECT& wa = mi.rcWork;
        int w = std::min(int(1600 * scale), int(wa.right - wa.left));
        int h = std::min(int(1000 * scale), int(wa.bottom - wa.top));
        int x = wa.left + (int(wa.right - wa.left) - w) / 2, y = wa.top + (int(wa.bottom - wa.top) - h) / 2;
        SetWindowPos(hwnd, nullptr, x, y, w, h, SWP_NOZORDER);
    }
    ShowWindow(hwnd, show);
    UpdateWindow(hwnd);

    IMGUI_CHECKVERSION();
    g_main.ctx = CreateUiContext(hwnd);

    GipbindAsync(L"");  // the adapter's status

    bool done = false;
    while (!done) {
        MSG msg;
        while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) {
            TranslateMessage(&msg);
            DispatchMessageW(&msg);
            if (msg.message == WM_QUIT) done = true;
        }
        if (done) break;
        g_log.Take(&g_ui.log, &g_ui.logSeen);
        if (g_ui.log.size() > 5000) g_ui.log.erase(g_ui.log.begin(), g_ui.log.begin() + long(g_ui.log.size() - 5000));

        // Show or hide the log window as asked, between frames.
        const bool logShown = g_logWin.hwnd && IsWindowVisible(g_logWin.hwnd);
        if (g_ui.logOpen && !logShown) {
            if (!ShowLogWindow(inst)) {
                g_ui.logOpen = false;
                printf("gipui: the log window could not open\n");
            }
        } else if (!g_ui.logOpen && logShown) {
            ShowWindow(g_logWin.hwnd, SW_HIDE);
        }

        const bool drawMain = !IsIconic(hwnd);
        const bool drawLog = g_ui.logOpen && g_logWin.ctx && !IsIconic(g_logWin.hwnd);
        if (drawMain) RenderSurface(g_main, DrawUi, 1);  // vsync paces the loop
        if (drawLog) RenderSurface(g_logWin, DrawLogWindow, drawMain ? 0 : 1);
        if (!drawMain && !drawLog) Sleep(50);  // both minimized: nothing to draw
    }

    g_driver.RequestStop(false);
    // A call into Windows' virtual pad DLL that never returns leaves the driver
    // thread unable to stop. Give it 5 s, then leave without it rather than
    // linger invisibly with the adapter still open.
    for (int i = 0; i < 50 && g_driver.state() != DriverHost::State::kStopped; ++i) Sleep(100);
    const bool stuck = g_driver.state() != DriverHost::State::kStopped;
    DestroyUiContext(g_logWin);
    DestroyUiContext(g_main);
    ReleaseSurface(g_logWin);
    ReleaseSurface(g_main);
    if (g_context) g_context->Release();
    if (g_device) g_device->Release();
    if (g_logWin.hwnd) DestroyWindow(g_logWin.hwnd);
    DestroyWindow(hwnd);
    UnregisterClassW(L"gipui-log", inst);
    UnregisterClassW(L"gipui", inst);
    if (stuck) TerminateProcess(GetCurrentProcess(), 1);  // skips joining the stuck thread
    return 0;
}
