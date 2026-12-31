// SPDX-License-Identifier: GPL-3.0-only
//
// gipui: the app named Oxide on screen, a window for our own Xbox Wireless
// Adapter driver. (gipui is its working name, kept by the exe, this source and
// the settings file.) It runs the driver (tools/gipdongle/driver.h) on a
// worker thread and shows:
//   - along the top: our driver, starting and stopping it, and
//     the headphones' controls under that; the logo and the name are in
//     the corner. It takes the adapter over by itself while it runs,
//     moving it to WinUSB (through gipbind) and starting our driver, and the
//     helper service (tools/gipsvc) gives it back to Microsoft's driver when
//     Oxide ends, however it ends;
//   - a row of virtual slots, each one of Windows' built-in virtual Xbox
//     controllers, showing what games see from it (its live XInput state) and
//     the controller plugged into it. Drag between slots to swap;
//   - the controllers, with the Pair button, connected or remembered, in a 2 x 2 grid of large live
//     drawings of their buttons, triggers and sticks, in each one's colour.
//     Drag one onto a slot. Customize names it, sets its colour, and shows
//     its details, tests, power off and settings;
//   - the log, in a window of its own (Show log, bottom left) under the radio's
//     figures and what the headphones play, with its
//     newest line beside that button for 20 s;
//   - themes after the major consoles (Theme, bottom right), for both
//     windows;
//   - with Close to tray on, an icon beside the clock. Closing the window then
//     only hides it, and the driver runs on;
//   - with Fix doubled controllers on (it is unless turned off), a variable in
//     the user's environment that makes SDL games list each controller once.
// It needs admin rights (virtual pads, driver switching), so it asks for them.
// Settings live in %ProgramData%\XboxControllerCustom\gipui.ini.
// Its icon is gipui.ico, linked in through gipui.rc and made from logo.svg.
// Drawn with Dear ImGui (MIT, third_party/imgui). See tools/gipui/README.md.

#include "../common/helper.h"
#include "../gipbind/adapter.h"
#include "../gipbind/run.h"
#include "../gipdongle/driver.h"
#include "gamewatch.h"
#include "sdlgames.h"

#include <d3d11.h>
#include <dwmapi.h>
#include <dxgi.h>
#include <fcntl.h>
#include <share.h>
#include <io.h>
#include <shellapi.h>
#include <xinput.h>

#include <cmath>
#include <functional>
#include <set>
#include <string>

#include "imgui.h"
#include "imgui_internal.h"  // ShadeVertsLinearColorGradientKeepAlpha
#include "imgui_impl_dx11.h"
#include "imgui_impl_win32.h"

#pragma comment(lib, "d3d11.lib")
#pragma comment(lib, "dwmapi.lib")
#pragma comment(lib, "dxgi.lib")
#pragma comment(lib, "shell32.lib")
#pragma comment(lib, "xinput.lib")

extern IMGUI_IMPL_API LRESULT ImGui_ImplWin32_WndProcHandler(HWND hWnd, UINT msg, WPARAM wParam, LPARAM lParam);

namespace {

// ---------------------------------------------------------------------------
// Log: everything printed to stdout (the driver, and gipbind run as a child)
// ---------------------------------------------------------------------------

class LogCapture {
public:
    // The log is also kept in %ProgramData%\XboxControllerCustom\oxide-log.txt,
    // so that it is still there after Oxide closes. The one before goes to
    // oxide-log.old.txt: at each start, and when it grows past maxBytes_.
    bool Start() {
        const std::wstring channel = ChannelFile();
        const std::wstring dir = channel.substr(0, channel.rfind(L'\\') + 1);
        path_ = dir + L"oxide-log.txt";
        old_ = dir + L"oxide-log.old.txt";
        NewFile("started");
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
                Keep(line);
                lines_.push_back(std::move(line));
                ++total_;
                if (lines_.size() > 5000) lines_.pop_front();
            }
        }
    }

    void NewFile(const char* why) {
        if (file_) fclose(file_);
        MoveFileExW(path_.c_str(), old_.c_str(), MOVEFILE_REPLACE_EXISTING);
        file_ = _wfsopen(path_.c_str(), L"w", _SH_DENYWR);  // others may read it meanwhile
        written_ = 0;
        if (!file_) return;
        SYSTEMTIME t = {};
        GetLocalTime(&t);
        written_ += size_t(fprintf(file_, "Oxide log, %s %04u-%02u-%02u %02u:%02u:%02u\n", why, t.wYear, t.wMonth,
                                   t.wDay, t.wHour, t.wMinute, t.wSecond));
        fflush(file_);
    }
    void Keep(const std::string& line) {
        if (!file_) return;
        fputs(line.c_str(), file_);
        fputc('\n', file_);
        fflush(file_);  // a crash loses nothing
        written_ += line.size() + 1;
        if (written_ > maxBytes_) NewFile("continued");
    }

    HANDLE wr_ = nullptr;
    std::wstring path_, old_;
    FILE* file_ = nullptr;
    size_t written_ = 0, maxBytes_ = 20u << 20;
    std::mutex mu_;
    std::deque<std::string> lines_;
    size_t total_ = 0;
};

LogCapture g_log;

// ---------------------------------------------------------------------------
// The adapter: gipbind, run as a child process, switches its driver, and
// AdapterWatch keeps an eye on it
// ---------------------------------------------------------------------------

std::atomic<bool> g_toolBusy{false};  // gipbind is running

struct AdapterStatus {
    bool known = false, present = false, onWinUsb = false;
};

// Looks at the adapter once a second for as long as something asks (the window
// and TakeOverStep, which asks in the tray too), so plugging it in, pulling it
// out or changing its driver elsewhere shows up by itself. It has a thread of
// its own because Windows can hold such a question up while it installs a
// device, and the window must not wait for that.
class AdapterWatch {
public:
    void Start() {
        std::thread([this] {
            for (;;) {
                WaitForSingleObject(shown_, INFINITE);
                if (!g_toolBusy) Look();  // GipbindAsync looks when gipbind is done
                Sleep(1000);
            }
        }).detach();
    }

    // What the last look found. The window calls this in every frame it draws.
    AdapterStatus Get() {
        SetEvent(shown_);
        std::lock_guard<std::mutex> lock(mu_);
        return status_;
    }

    // Looks now.
    void Look() {
        std::lock_guard<std::mutex> one(lookMu_);  // the newest look is stored last
        const adapter::State now = adapter::Look();
        AdapterStatus s;
        s.known = true;
        s.present = now.present;
        s.onWinUsb = _wcsicmp(now.service.c_str(), adapter::kWinUsbService) == 0;
        std::lock_guard<std::mutex> lock(mu_);
        status_ = s;
    }

private:
    const HANDLE shown_ = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    std::mutex lookMu_, mu_;
    AdapterStatus status_;
};

AdapterWatch g_adapter;

// Runs gipbind with `args` in the background, then looks at the adapter again.
void GipbindAsync(const wchar_t* args) {
    if (g_toolBusy.exchange(true)) return;
    std::wstring a = args;
    std::thread([a] {
        printf("> gipbind %ls\n", a.c_str());
        DWORD code = 0;
        if (RunGipbind(a, &code)) printf("> gipbind %ls finished (exit code %lu)\n", a.c_str(), code);
        g_adapter.Look();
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
        bool bridge = true;  // virtual pads; off only in tests, as creating them needs administrator rights
        std::array<Slot, kSlots> slots = {};
        std::map<Mac, ControllerSettings> settings;
        bool headphones = false, headphonesCopy = false;
        std::wstring headphonesDevice;  // the controllers' own output; empty: picked automatically
    };

    ~DriverHost() {
        RequestStop(false);
        Join();
    }

    // Waits for a stopped driver's thread to end.
    void Join() {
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

    // Runs `fn` on the driver's thread.
    void Post(std::function<void(Radio&)> fn) {
        if (state_ != State::kRunning) return;
        {
            std::lock_guard<std::mutex> lock(cmdMu_);
            cmds_.push_back(std::move(fn));
        }
        inbox_.Wake();
    }

    // Copies the driver's state for the window (UI thread only). Neither side
    // ever waits for the other: the driver thread makes the copy when asked
    // (Publish) and passes it on whole, so the window cannot hold up the
    // controllers' inputs, and while the driver thread is busy (creating or
    // removing a virtual pad can take a while, and Windows may need this
    // thread to keep running meanwhile), this returns the last copy.
    bool Snapshot(RadioView* r, std::vector<ControllerView>* c, std::array<SlotView, kSlots>* s) {
        if (std::unique_ptr<Copy> fresh{fresh_.exchange(nullptr)}) {
            copy_ = std::move(*fresh);
            lastFresh_ = GetTickCount64();
        }
        wantCopy_ = true;
        if (state_ != State::kRunning && state_ != State::kStopping) {  // nothing runs, so nothing is late
            copy_.running = false;
            lastFresh_ = GetTickCount64();
        }
        if (!copy_.running) return false;
        *r = copy_.radio;
        *c = copy_.controllers;
        *s = copy_.slots;
        return true;
    }

    // How long since Snapshot last got a fresh copy (UI thread only).
    ULONGLONG BusyMs() const { return GetTickCount64() - lastFresh_; }

private:
    struct Copy {
        bool running = false;
        RadioView radio;
        std::vector<ControllerView> controllers;
        std::array<SlotView, kSlots> slots;
    };

    // Driver thread: a copy for the window, if it asked for one: between
    // messages when it can be (`idle`), or 50 ms later at the latest.
    void Publish(Radio& radio, bool idle) {
        if (!wantCopy_) return;
        const ULONGLONG now = GetTickCount64();
        if (!idle && now < lastPublish_ + 50) return;
        wantCopy_ = false;
        lastPublish_ = now;
        auto copy = std::make_unique<Copy>();
        copy->running = true;
        radio.Snapshot(&copy->radio, &copy->controllers, &copy->slots);
        delete fresh_.exchange(copy.release());
    }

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
        // The virtual pad DLL uses COM, in the process's multithreaded
        // apartment, which wWinMain keeps for as long as Oxide runs.
        CoInitializeEx(nullptr, COINIT_MULTITHREADED);
        // A radio that passes on nonsense (Radio::RadioBroken) is started again,
        // which resets the chip; twice in a row at most.
        constexpr int kRestarts = 2;
        // So is one where a controller's connection stalled (Radio::StalledCheck),
        // and pairing goes on if it was on. After three of those in a row with no
        // controller getting through, a stalled controller is only dropped, so
        // that one faulty controller can't keep the others out.
        constexpr int kStallRestarts = 3;
        stallRestarts_ = 0;
        pairAgain_ = false;
        for (int restarts = 0;;) {
            const ULONGLONG started = GetTickCount64();
            const End end = RunOnce(o, stallRestarts_ < kStallRestarts);
            if (end == End::kStopped || stop_) break;
            if (end == End::kStalled) {
                ++stallRestarts_;
                printf("Starting the driver again, which resets the adapter's chip...\n");
                state_ = State::kStarting;
                continue;
            }
            if (GetTickCount64() - started > 10 * 60 * 1000) restarts = 0;  // it worked for a while
            if (restarts++ == kRestarts) {
                Fail("The adapter still passes on nonsense after being reset. Unplug it, plug it back in, then press "
                     "Start.");
                break;
            }
            printf("Starting the driver again, which resets the adapter...\n");
            state_ = State::kStarting;
        }
        state_ = State::kStopped;
    }

    static void LoadChoices(const Radio& radio, Options* o) {
        o->slots = radio.Slots();  // LoadSlots takes only the choices from it, not the pads
        o->settings = radio.Settings();
        o->headphones = radio.Headphones(&o->headphonesDevice, &o->headphonesCopy);
    }

    // Why a run of the driver ended: stopped or failed, the radio passes on
    // nonsense, or a controller's connection stalled.
    enum class End { kStopped, kNonsense, kStalled };

    // One run of the driver. If it has to start again, `o` gets what was changed
    // since it started: slots, controllers' settings and headphones.
    End RunOnce(Options& o, bool stallRestart) {
        printf("Starting the driver...\n");
        {
            std::lock_guard<std::mutex> lock(errMu_);
            error_.clear();
        }
        std::vector<uint8_t> fw;
        Dongle d;
        if (!LoadFirmwareFile(&fw) || !d.Open() || !PrintIdentity(d) || !StartFirmware(d, fw)) {
            Fail(d.OpenError() == ERROR_ACCESS_DENIED
                     ? "Another program has the adapter open (gipdongle, or Oxide from another folder). Close it, then "
                       "press Start."
                     : "The driver could not start. Is the adapter on WinUSB? (See the log.)");
            return End::kStopped;
        }
        d.FlushInPipes();
        inbox_.Clear();  // a run before this one may have left messages
        g_inbox = &inbox_;
        std::atomic<bool> readersStop{false};
        std::thread events(PipeReader, d.usb(), kEpInEvents, kEventBufLen, &readersStop, &inbox_);
        std::thread frames(PipeReader, d.usb(), kEpInWlan, kWlanBufLen, &readersStop, &inbox_);

        Radio radio(d);
        radio.SetRumbleTest(RumbleTest::kNone);
        radio.LoadSlots(o.slots);
        radio.LoadSettings(o.settings);
        if (o.bridge) {  // not in tests
            radio.OpenBatteryLog(BatteryLogFile());
            radio.OpenTelemetryLog(TelemetryLogFile());
        }
        if (o.bridge) radio.SetBridge(true);
        radio.SetAuth(true);  // without it, controllers paired here lose their pairing once Oxide ends (TellMicrosoft)
        if (o.headphones) radio.SetHeadphones(true, o.headphonesDevice, o.headphonesCopy);
        radio.AllowStallRestart(stallRestart);
        End ended = End::kStopped;
        if (radio.Init()) {  // pairing waits for Pair or the adapter's button
            state_ = State::kRunning;
            printf("Driver running. Turn a controller on; to pair a new one, press Pair (or the adapter's button).\n");
            if (pairAgain_) radio.TogglePairing(true);
            pairAgain_ = false;
            Message m;
            RaisedThread raised;  // inputs and sound ahead of a busy game
            while (!stop_) {
                bool got = inbox_.Pop(&m, radio.AudioPending()     ? 1
                                          : radio.RumblePending()  ? 2
                                          : radio.PadsPending()    ? 5
                                          : radio.PointerPending() ? kPointerTickMs
                                                                   : 20);
                std::deque<std::function<void(Radio&)>> cmds;
                {
                    std::lock_guard<std::mutex> lock(cmdMu_);
                    cmds.swap(cmds_);
                }
                if (got) Handle(radio, m);
                for (auto& fn : cmds) fn(radio);
                radio.PumpRumble();
                radio.Tick();
                Publish(radio, !got);
                if (radio.RadioBroken() && !radio.HasClients()) {
                    ended = End::kNonsense;
                    break;
                }
                if (radio.AnySpoke()) stallRestarts_ = 0;
                if (radio.RadioStalled() && !radio.HasClients()) {
                    ended = End::kStalled;
                    pairAgain_ = radio.Pairing();
                    break;
                }
            }
            if (ended != End::kStopped) LoadChoices(radio, &o);
            state_ = State::kStopping;
            if (powerOff_) {
                radio.PowerOffClients();
                ULONGLONG end = GetTickCount64() + 5000;
                while (radio.HasClients() && GetTickCount64() < end) {
                    if (inbox_.Pop(&m, 100)) Handle(radio, m);
                    Publish(radio, true);
                }
            }
            radio.Shutdown();
            radio.PrintSummary();
            delete fresh_.exchange(nullptr);
        } else {
            Fail("Radio init failed. (See the log.)");
        }
        readersStop = true;
        events.join();
        frames.join();
        g_inbox = nullptr;
        printf("Driver stopped.\n");
        return ended;
    }

    std::thread thread_;
    std::atomic<State> state_{State::kStopped};
    std::atomic<bool> stop_{false}, powerOff_{false};
    int stallRestarts_ = 0;   // driver thread only: in a row, see Run
    bool pairAgain_ = false;  // driver thread only: pairing was on when it had to start again
    std::mutex cmdMu_, errMu_;
    Inbox inbox_;
    std::deque<std::function<void(Radio&)>> cmds_;
    std::string error_;
    // Snapshot's last copy (UI thread only)
    std::atomic<Copy*> fresh_{nullptr};    // made by the driver thread, taken by the window
    std::atomic<bool> wantCopy_{false};
    ULONGLONG lastPublish_ = 0;            // driver thread only
    Copy copy_;                            // the window's
    ULONGLONG lastFresh_ = 0;
};

DriverHost g_driver;
// Whether a game is using the controllers, for the desktop controls.
gamewatch::Watch g_watch;

// ---------------------------------------------------------------------------
// Themes: colour schemes after the major consoles. They borrow each console's
// colours only (no logos or artwork). The controller drawing stays an Xbox
// controller; a theme recolours it, and the PlayStation ones label its face
// buttons with shapes in the places they share (cross for A, circle for B,
// square for X, triangle for Y). An empty slot is the outline of the console's
// own controller port (Port).
// ---------------------------------------------------------------------------

enum class Glyphs { kLetters, kShapes };

// What an empty slot is drawn as: the outline of the console's controller
// port, or of what stands in for one where the console has none.
// docs/controller-ports.md has where each shape comes from.
enum class Port {
    kUsbA,         // Xbox One, Xbox Series X|S, Xbox 360 and PlayStation 3
    kXbox,         // Xbox: its own controller port, a wide pill
    kUsbC,         // PlayStation 5
    kPlayStation,  // PlayStation and PlayStation 2
    kNes,
    kSnes,
    kN64,
    kGameCube,     // GameCube, and the Switch, where many play with GameCube controllers through its adapter
    kWiiRemote,    // Wii: the Remote's extension connector, where the Nunchuk plugs in
    kGameBoyLink,  // Game Boy: the link port
    kDSubRounded,  // Genesis: a 9-pin D moulded with round corners
    kDSubSquare,   // Atari 2600: the same D with sharper corners
    kDreamcast,
};

struct Theme {
    const char* id;     // kept in gipui.ini
    const char* name;
    const char* maker;  // the picker groups themes by maker
    bool light;         // dark text on light backgrounds
    bool outlined;      // buttons and fields get a border (the pixel-era looks)
    float rounding;     // corner radius at 100%
    // 0xRRGGBB from here on
    uint32_t bg, panel, card, border, text, muted;
    uint32_t button, accent;    // buttons; check marks, slider grabs, tabs
    uint32_t live, warn, info;  // working, trouble, pairing
    // the controller drawing: the body and its outline, the sticks and D-pad at
    // rest, anything pressed, the dark parts (bumpers, stick bases, face
    // buttons, back shell), and the label colour to fall back on where a face
    // button's own would not show. A body colour chosen in Customize replaces
    // all but the pressed and label colours with shades of itself.
    uint32_t padBody, padEdge, padIdle, padHot, padWell, padText;
    uint32_t face[4];  // A, B, X, Y: bottom, right, left, top
    Glyphs glyphs;
    Port port;  // the outline of an empty slot
};

// clang-format off
const Theme kThemes[] = {
    // id           name               maker        light  outl.  round
    {"xboxone",     "Xbox One",        "Microsoft", false, false, 4,
     0x171A1F, 0x1F2129, 0x1C1F26, 0x3B404D, 0xE6EBF0, 0x8A929E,
     0x335C45, 0x73D98C, 0x5DCAA5, 0xFF9966, 0x80D9FF,
     0x343A46, 0x5A6270, 0x4E5664, 0x78C8FF, 0x1E2128, 0xE6EBF0,
     {0x6EC44A, 0xE24A3C, 0x4092E4, 0xECC43C}, Glyphs::kLetters, Port::kUsbA},
    {"xboxseries",  "Xbox Series X|S", "Microsoft", false, false, 6,
     0x0C0C0D, 0x151617, 0x1A1B1D, 0x2E3033, 0xF0F0F0, 0x8E9196,
     0x107C10, 0x5BC236, 0x5BC236, 0xFF8A65, 0x7FD3FF,
     0x222326, 0x3E4044, 0x3A3C41, 0x9BF00B, 0x0E0E0F, 0xE8E8E8,
     {0x5DBB3F, 0xE0443A, 0x3B8EDB, 0xEFC23A}, Glyphs::kLetters, Port::kUsbA},
    {"xbox360",     "Xbox 360",        "Microsoft", true,  false, 6,
     0xE4E7EA, 0xF2F3F5, 0xFFFFFF, 0xC3C8CE, 0x22262A, 0x646C76,
     0xB4DB82, 0x3F9418, 0x2B7F17, 0xC2410C, 0x1E6FB5,
     0xF4F5F6, 0xA9AFB6, 0xC9CED4, 0x6CC417, 0x8E959D, 0x2B2F33,
     {0x5DAE2F, 0xD93A2E, 0x2F7BD0, 0xE8B91E}, Glyphs::kLetters, Port::kUsbA},
    {"xbox",        "Xbox",            "Microsoft", false, false, 3,
     0x050805, 0x0B120A, 0x0F190D, 0x2B4A20, 0xE2F4C8, 0x84A070,
     0x3C6E0F, 0xB4E61E, 0xA5E12D, 0xFF8038, 0xE8F25A,
     0x1B1D19, 0x444A3C, 0x353A2E, 0xB4E61E, 0x0A0C09, 0xE2F4C8,
     {0x52B043, 0xD8362E, 0x2F6BD8, 0xE6C41F}, Glyphs::kLetters, Port::kXbox},

    {"ps1",         "PlayStation",     "Sony",      true,  false, 3,
     0xCDCED1, 0xDCDDDF, 0xE9EAEB, 0xA2A4A9, 0x1E1F22, 0x52555B,
     0xB9C0D8, 0x2E5FB0, 0x0B7A3B, 0xB3202A, 0x2E5FB0,
     0xC4C5C8, 0x8C8E93, 0x85878D, 0x2E5FB0, 0x46484D, 0xF2F2F4,
     {0x6E9BE0, 0xE8505A, 0xDA78BC, 0x24B394}, Glyphs::kShapes, Port::kPlayStation},
    {"ps2",         "PlayStation 2",   "Sony",      false, false, 2,
     0x0A0B0F, 0x13151B, 0x171A21, 0x2A2F3B, 0xE7E9EF, 0x878D9A,
     0x1F3F99, 0x5B8CFF, 0x58B7FF, 0xFF6B5B, 0x8FB3FF,
     0x1B1C20, 0x3A3D45, 0x30333A, 0x4A7DFF, 0x0B0C0E, 0xE7E9EF,
     {0x7FA8E8, 0xF06A72, 0xE08BC8, 0x3CC7A6}, Glyphs::kShapes, Port::kPlayStation},
    {"ps3",         "PlayStation 3",   "Sony",      false, false, 6,
     0x08080A, 0x111114, 0x17171B, 0x35363D, 0xEDEEF2, 0x8C8E97,
     0x3A3D47, 0xC8CDD7, 0x5BE37D, 0xFF5A4D, 0x8FB8FF,
     0x1C1C20, 0x46474F, 0x33343A, 0xE5383B, 0x0B0B0D, 0xEDEEF2,
     {0x7FA8E8, 0xF06A72, 0xE08BC8, 0x3CC7A6}, Glyphs::kShapes, Port::kUsbA},
    {"ps5",         "PlayStation 5",   "Sony",      false, false, 10,
     0x0B1020, 0x121A33, 0x16203D, 0x2A365E, 0xF2F4FA, 0x8E98B8,
     0x0070D1, 0x4BA3FF, 0x5CC8FF, 0xFF7A6B, 0xA9CCFF,
     0xE8EBF1, 0xA7ADBB, 0x2B2F3A, 0x3D9BFF, 0x1C1F27, 0xF2F4FA,
     {0x8DB4F0, 0xF08C92, 0xE6A1D3, 0x6FD8C0}, Glyphs::kShapes, Port::kUsbC},

    {"nes",         "NES",             "Nintendo",  false, true,  0,
     0x1E1E1F, 0x2A2A2B, 0x313132, 0x4C4C4E, 0xE9E8E4, 0xA09F9A,
     0xB71C1C, 0xE53935, 0x8BD17C, 0xFF7043, 0x90CAF9,
     0xCFCECA, 0x8D8C88, 0x505054, 0xE53935, 0x3A3A3B, 0xE9E8E4,
     {0xD32F2F, 0xD32F2F, 0xD32F2F, 0xD32F2F}, Glyphs::kLetters, Port::kNes},
    {"snes",        "Super Nintendo",  "Nintendo",  true,  false, 5,
     0xD0D0D7, 0xDEDEE5, 0xE9E9EE, 0xA4A3B3, 0x211F2D, 0x58566A,
     0xBDB6E3, 0x5B4E9A, 0x2F7D3B, 0xB0303C, 0x4B4FB5,
     0xDADADF, 0x9C9AA8, 0x4A4757, 0x7B68D8, 0x5E5C6C, 0xF2F1F7,
     {0xE6B71E, 0xD12F3A, 0x2E9A4B, 0x2B5FC2}, Glyphs::kLetters, Port::kSnes},
    {"n64",         "Nintendo 64",     "Nintendo",  false, false, 6,
     0x1D1E23, 0x26282E, 0x2B2D34, 0x41444D, 0xEDEDED, 0x9A9EA8,
     0x2E4EB2, 0xF2C12E, 0x4CC266, 0xEF5350, 0xF2C12E,
     0x9C9EA3, 0x6C6E73, 0x4A4C52, 0xF2C12E, 0x2F3136, 0xEDEDED,
     {0x2F4FB4, 0x2E9E46, 0xF2C12E, 0xD7262E}, Glyphs::kLetters, Port::kN64},
    {"gamecube",    "GameCube",        "Nintendo",  false, false, 8,
     0x1A152C, 0x221C3A, 0x282144, 0x40376A, 0xEFEBF9, 0xA59DC4,
     0x5646A6, 0x9D8BFF, 0x4CD08A, 0xFF6B5E, 0xC3B5FF,
     0x5B50A3, 0x8479C4, 0x3C3470, 0xF5C518, 0x2A2452, 0xEFEBF9,
     {0x2BB673, 0xE0453B, 0xC9C5D6, 0xC9C5D6}, Glyphs::kLetters, Port::kGameCube},
    {"wii",         "Wii",             "Nintendo",  true,  false, 12,
     0xECEFF3, 0xF7F9FB, 0xFFFFFF, 0xCBD3DC, 0x283039, 0x66717D,
     0xC4ECFA, 0x18A6DD, 0x0B76A3, 0xD23F3A, 0x0B76A3,
     0xF5F6F7, 0xB5BCC4, 0xD3D8DE, 0x34BEED, 0xA3AAB2, 0x283039,
     {0x34BEED, 0x34BEED, 0x34BEED, 0x34BEED}, Glyphs::kLetters, Port::kWiiRemote},
    {"switch",      "Nintendo Switch", "Nintendo",  false, false, 12,
     0x1B1B1D, 0x232325, 0x2A2A2D, 0x3D3D41, 0xF1F1F1, 0x9C9CA1,
     0xC8101E, 0x00C3E3, 0x00C3E3, 0xFF4554, 0x00C3E3,
     0x323236, 0x505056, 0x4A4A50, 0xFF4554, 0x161618, 0xF1F1F1,
     {0xFF4554, 0xFF4554, 0x00C3E3, 0x00C3E3}, Glyphs::kLetters, Port::kGameCube},
    {"gameboy",     "Game Boy",        "Nintendo",  true,  true,  0,
     0x9BBC0F, 0x8BAC0F, 0x9BBC0F, 0x306230, 0x0F380F, 0x306230,
     0x9BBC0F, 0x0F380F, 0x0F380F, 0x7A2E0E, 0x0F380F,
     0x8BAC0F, 0x306230, 0x306230, 0x0F380F, 0x306230, 0x9BBC0F,
     {0x0F380F, 0x0F380F, 0x0F380F, 0x0F380F}, Glyphs::kLetters, Port::kGameBoyLink},

    {"genesis",     "Genesis",         "Sega",      false, false, 3,
     0x0B0B0B, 0x151515, 0x1A1A1A, 0x343434, 0xEDEDED, 0x939393,
     0xB3121D, 0xE2231A, 0x4DA3FF, 0xFF6A4D, 0x4DA3FF,
     0x1C1C1C, 0x3C3C3C, 0x343434, 0xE2231A, 0x0A0A0A, 0xEDEDED,
     {0xBDBDBD, 0xBDBDBD, 0xBDBDBD, 0xBDBDBD}, Glyphs::kLetters, Port::kDSubRounded},
    {"dreamcast",   "Dreamcast",       "Sega",      true,  false, 8,
     0xEBEBE6, 0xF5F5F1, 0xFFFFFF, 0xCDCDC5, 0x25272A, 0x676A6F,
     0xF7B088, 0xE0581A, 0x1565C0, 0xC62828, 0x1565C0,
     0xF0F0EB, 0xB3B3AB, 0xCACAC2, 0xF26A21, 0x9E9E96, 0x2B2B2B,
     {0xE03A3E, 0x2F6FD6, 0xF2C230, 0x2EA055}, Glyphs::kLetters, Port::kDreamcast},

    {"atari2600",   "Atari 2600",      "Atari",     false, true,  0,
     0x16100B, 0x21170F, 0x281D13, 0x4B3726, 0xF2E7D7, 0xA9957C,
     0x6E4322, 0xE8731C, 0xF0B24A, 0xE5533B, 0xE8731C,
     0x1B1B1B, 0x3D3D3D, 0x363636, 0xD2401E, 0x0B0B0B, 0xF2E7D7,
     {0xC8321E, 0xC8321E, 0xC8321E, 0xC8321E}, Glyphs::kLetters, Port::kDSubSquare},
};
// clang-format on
constexpr int kThemeCount = int(sizeof kThemes / sizeof kThemes[0]);

int g_theme = 0;          // the chosen theme (saved)
int g_themePreview = -1;  // the one pointed at in the theme menu, shown meanwhile

int ThemeShown() { return g_themePreview >= 0 ? g_themePreview : g_theme; }
const Theme& T() { return kThemes[ThemeShown()]; }

ImVec4 Vec(uint32_t rgb, float a = 1) {
    return ImVec4(float((rgb >> 16) & 0xFF) / 255.0f, float((rgb >> 8) & 0xFF) / 255.0f, float(rgb & 0xFF) / 255.0f, a);
}
ImU32 Col(uint32_t rgb, float a = 1) { return ImGui::ColorConvertFloat4ToU32(Vec(rgb, a)); }

// a, moved toward b by t (0-1)
uint32_t Mix(uint32_t a, uint32_t b, float t) {
    uint32_t out = 0;
    for (int shift = 0; shift <= 16; shift += 8) {
        const float x = float((a >> shift) & 0xFF), y = float((b >> shift) & 0xFF);
        out |= uint32_t(x + (y - x) * t + 0.5f) << shift;
    }
    return out;
}

// WCAG relative luminance and contrast ratio.
float Luminance(uint32_t rgb) {
    auto lin = [](uint32_t v) {
        const float c = float(v & 0xFF) / 255.0f;
        return c <= 0.03928f ? c / 12.92f : powf((c + 0.055f) / 1.055f, 2.4f);
    };
    return 0.2126f * lin(rgb >> 16) + 0.7152f * lin(rgb >> 8) + 0.0722f * lin(rgb);
}
float Contrast(uint32_t a, uint32_t b) {
    const float x = Luminance(a), y = Luminance(b);
    return (std::max(x, y) + 0.05f) / (std::min(x, y) + 0.05f);
}

// A background that `text` reads on (4.5:1): moved away from the text's
// brightness as far as needed.
uint32_t Readable(uint32_t bg, uint32_t text) {
    const uint32_t away = Luminance(text) > 0.18f ? 0x000000 : 0xFFFFFF;
    for (int i = 0; i < 30 && Contrast(bg, text) < 4.5f; ++i) bg = Mix(bg, away, 0.08f);
    return bg;
}

// A hovered or pressed shade of a background with text on it: lighter on dark
// themes and darker on light ones, or the other way if the text would stop
// reading.
uint32_t Shade(uint32_t bg, uint32_t text, bool light, float t) {
    const uint32_t lifted = Mix(bg, light ? 0x000000 : 0xFFFFFF, t);
    return Contrast(lifted, text) >= 4.5f ? lifted : Readable(Mix(bg, light ? 0xFFFFFF : 0x000000, t), text);
}

// The theme's colours and corners for the current ImGui context. Sizes come
// from SetupStyle; `scale` is the window's DPI scale.
void ApplyTheme(const Theme& t, float scale) {
    ImGuiStyle& style = ImGui::GetStyle();
    if (t.light)
        ImGui::StyleColorsLight(&style);
    else
        ImGui::StyleColorsDark(&style);
    ImVec4* c = style.Colors;
    auto set = [c](ImGuiCol i, uint32_t rgb, float a = 1) { c[i] = Vec(rgb, a); };
    const uint32_t frame = Readable(Mix(t.card, t.text, 0.08f), t.text);
    const uint32_t button = Readable(t.button, t.text);
    const uint32_t header = Readable(Mix(t.card, t.accent, 0.30f), t.text);
    const uint32_t tab = Readable(Mix(t.panel, t.accent, 0.15f), t.text);
    const uint32_t tabOn = Readable(Mix(t.panel, t.accent, 0.32f), t.text);
    const uint32_t title = Readable(Mix(t.card, t.accent, 0.25f), t.text);
    set(ImGuiCol_Text, t.text);
    set(ImGuiCol_TextDisabled, t.muted);
    set(ImGuiCol_WindowBg, t.bg);
    set(ImGuiCol_ChildBg, t.panel);
    set(ImGuiCol_PopupBg, t.card);
    set(ImGuiCol_Border, t.border);
    set(ImGuiCol_BorderShadow, 0, 0);
    set(ImGuiCol_FrameBg, frame);
    set(ImGuiCol_FrameBgHovered, Readable(Mix(frame, t.accent, 0.18f), t.text));
    set(ImGuiCol_FrameBgActive, Readable(Mix(frame, t.accent, 0.30f), t.text));
    set(ImGuiCol_CheckboxSelectedBg, frame);
    set(ImGuiCol_TitleBg, title);
    set(ImGuiCol_TitleBgActive, title);
    set(ImGuiCol_TitleBgCollapsed, title);
    set(ImGuiCol_MenuBarBg, t.panel);
    set(ImGuiCol_ScrollbarBg, t.panel, 0);
    set(ImGuiCol_ScrollbarGrab, Mix(t.panel, t.muted, 0.5f));
    set(ImGuiCol_ScrollbarGrabHovered, Mix(t.panel, t.muted, 0.75f));
    set(ImGuiCol_ScrollbarGrabActive, t.muted);
    set(ImGuiCol_CheckMark, t.accent);
    set(ImGuiCol_SliderGrab, t.accent);
    set(ImGuiCol_SliderGrabActive, Mix(t.accent, t.light ? 0x000000 : 0xFFFFFF, 0.2f));
    set(ImGuiCol_Button, button);
    set(ImGuiCol_ButtonHovered, Shade(button, t.text, t.light, 0.12f));
    set(ImGuiCol_ButtonActive, Shade(button, t.text, t.light, 0.22f));
    set(ImGuiCol_Header, header);
    set(ImGuiCol_HeaderHovered, Shade(header, t.text, t.light, 0.10f));
    set(ImGuiCol_HeaderActive, Shade(header, t.text, t.light, 0.18f));
    set(ImGuiCol_Separator, t.border);
    set(ImGuiCol_SeparatorHovered, t.accent);
    set(ImGuiCol_SeparatorActive, t.accent);
    set(ImGuiCol_ResizeGrip, t.border, 0.5f);
    set(ImGuiCol_ResizeGripHovered, t.accent, 0.7f);
    set(ImGuiCol_ResizeGripActive, t.accent);
    set(ImGuiCol_InputTextCursor, t.text);
    set(ImGuiCol_Tab, tab);
    set(ImGuiCol_TabHovered, Shade(tabOn, t.text, t.light, 0.10f));
    set(ImGuiCol_TabSelected, tabOn);
    set(ImGuiCol_TabSelectedOverline, t.accent);
    set(ImGuiCol_TabDimmed, tab);
    set(ImGuiCol_TabDimmedSelected, tabOn);
    set(ImGuiCol_TabDimmedSelectedOverline, t.border);
    set(ImGuiCol_PlotLines, t.muted);
    set(ImGuiCol_PlotLinesHovered, t.accent);
    set(ImGuiCol_PlotHistogram, t.live);
    set(ImGuiCol_PlotHistogramHovered, t.live);
    set(ImGuiCol_TableHeaderBg, frame);
    set(ImGuiCol_TableBorderStrong, t.border);
    set(ImGuiCol_TableBorderLight, t.border);
    set(ImGuiCol_TextLink, t.info);
    set(ImGuiCol_TextSelectedBg, t.accent, 0.35f);
    set(ImGuiCol_TreeLines, t.border);
    set(ImGuiCol_DragDropTarget, t.accent);
    set(ImGuiCol_NavCursor, t.accent);
    c[ImGuiCol_ModalWindowDimBg] = t.light ? ImVec4(0.15f, 0.15f, 0.15f, 0.35f) : ImVec4(0, 0, 0, 0.55f);
    style.FrameRounding = style.GrabRounding = style.PopupRounding = style.TabRounding = t.rounding * scale;
    style.ChildRounding = t.rounding * 1.5f * scale;
    style.FrameBorderSize = t.outlined ? 1.0f : 0.0f;
}

// The title bar to match: dark or light (Windows 10 and 11), and on Windows 11
// the theme's own colours. Windows 10 repaints the title bar only when the
// window's active state changes, so that is toggled and put back.
void ThemeTitleBar(HWND hwnd, const Theme& t) {
    const BOOL dark = !t.light;
    DwmSetWindowAttribute(hwnd, 20 /* DWMWA_USE_IMMERSIVE_DARK_MODE */, &dark, sizeof dark);
    const COLORREF caption = RGB((t.bg >> 16) & 0xFF, (t.bg >> 8) & 0xFF, t.bg & 0xFF);
    const COLORREF text = RGB((t.text >> 16) & 0xFF, (t.text >> 8) & 0xFF, t.text & 0xFF);
    DwmSetWindowAttribute(hwnd, 35 /* DWMWA_CAPTION_COLOR */, &caption, sizeof caption);
    DwmSetWindowAttribute(hwnd, 36 /* DWMWA_TEXT_COLOR */, &text, sizeof text);
    if (IsWindowVisible(hwnd)) {
        const BOOL active = GetForegroundWindow() == hwnd;
        DefWindowProcW(hwnd, WM_NCACTIVATE, !active, 0);
        DefWindowProcW(hwnd, WM_NCACTIVATE, active, 0);
    }
}

// ---------------------------------------------------------------------------
// Settings file
// ---------------------------------------------------------------------------

struct Config {
    std::array<Slot, kSlots> slots = {};  // assigned, addr and reserve are used
    std::map<Mac, ControllerSettings> settings;
    std::map<Mac, std::string> models;  // the last model seen per address, for display
    std::map<Mac, uint32_t> colors;     // body colour (0xRRGGBB) chosen in Customize
    bool headphones = false;            // sound to the controllers' headset jacks
    std::wstring headphonesDevice;      // the controllers' own output, Windows' while they play; empty: automatic
    bool headphonesCopy = false;        // the speakers play along
    bool closeToTray = false;           // closing the window only hides it; the tray icon brings it back
    bool offOnClose = true;             // the controllers turn off when Oxide closes
    bool fixDoubled = true;             // SDL games list each controller once (sdlgames.h)
};

Config g_config;

// The settings file is under %ProgramData%, which is one folder whatever
// starts gipui. It used to be under %LOCALAPPDATA%, but Windows gives a program
// started from a packaged app (a Store-style one) that app's private copy of
// AppData, so gipui found different settings depending on what had started it.
std::wstring ConfigPath() {
    wchar_t base[MAX_PATH] = {};
    GetEnvironmentVariableW(L"ProgramData", base, MAX_PATH);
    std::wstring dir = std::wstring(base) + L"\\XboxControllerCustom";
    CreateDirectoryW(dir.c_str(), nullptr);
    return dir + L"\\gipui.ini";
}

// Where the settings were kept before. Read once, when ConfigPath() has none yet.
std::wstring OldConfigPath() {
    wchar_t base[MAX_PATH] = {};
    GetEnvironmentVariableW(L"LOCALAPPDATA", base, MAX_PATH);
    return std::wstring(base) + L"\\XboxControllerCustom\\gipui.ini";
}

void SaveConfig();

bool ParseMac(const std::string& s, Mac* m) {
    unsigned v[6];
    if (sscanf_s(s.c_str(), "%x:%x:%x:%x:%x:%x", &v[0], &v[1], &v[2], &v[3], &v[4], &v[5]) != 6) return false;
    for (int i = 0; i < 6; ++i) (*m)[size_t(i)] = uint8_t(v[i]);
    return true;
}

void LoadConfig() {
    FILE* f = nullptr;
    bool fromOld = false;
    if (_wfopen_s(&f, ConfigPath().c_str(), L"r") != 0 || !f) {
        if (_wfopen_s(&f, OldConfigPath().c_str(), L"r") != 0 || !f) return;
        fromOld = true;
    }
    char line[512];
    while (fgets(line, sizeof line, f)) {
        std::string s = line;
        while (!s.empty() && (s.back() == '\n' || s.back() == '\r')) s.pop_back();
        size_t eq = s.find('=');
        if (eq == std::string::npos) continue;
        std::string key = s.substr(0, eq), val = s.substr(eq + 1);
        Mac m;
        if (key == "closetotray") {
            g_config.closeToTray = val == "1";
        } else if (key == "offonclose") {
            g_config.offOnClose = val == "1";
        } else if (key == "fixdoubled") {
            g_config.fixDoubled = val == "1";
        } else if (key == "headphones") {
            g_config.headphones = val == "1";
        } else if (key == "headphones.copy") {
            g_config.headphonesCopy = val == "1";
        } else if (key == "headphones.device") {
            int n = MultiByteToWideChar(CP_UTF8, 0, val.c_str(), -1, nullptr, 0);
            std::wstring w(n > 0 ? size_t(n - 1) : 0, L'\0');
            if (n > 1) MultiByteToWideChar(CP_UTF8, 0, val.c_str(), -1, w.data(), n);
            g_config.headphonesDevice = w;
        } else if (key == "theme") {
            for (int i = 0; i < kThemeCount; ++i)
                if (val == kThemes[i].id) g_theme = i;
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
            if (field == "smartrumble") cs.smartRumble = val == "1";
            if (field == "smartstrength") cs.smartStrength = uint8_t(std::clamp(atoi(val.c_str()), 0, 100));
            if (field == "smartlt") cs.smartTrigger[0] = val == "1";
            if (field == "smartrt") cs.smartTrigger[1] = val == "1";
            if (field == "led") cs.ledBrightness = uint8_t(std::clamp(atoi(val.c_str()), 0, 50));
            if (field == "ledbattery") cs.ledFollowsBattery = val == "1";
            if (field == "rechargeable") cs.rechargeable = val == "1";
            if (field == "headphones") cs.headphones = val == "1";
            if (field == "hpvolume") cs.headphoneVolume = uint8_t(std::clamp(atoi(val.c_str()), 0, 100));
            if (field == "sidetone") cs.sidetone = uint8_t(std::clamp(atoi(val.c_str()), 0, 100));
            if (field == "idleoff") cs.idleOffMinutes = uint8_t(std::clamp(atoi(val.c_str()), 0, 240));
            if (field == "desktop") cs.desktop = val == "1";
            if (field == "pointer") cs.pointerSpeed = uint8_t(std::clamp(atoi(val.c_str()), 1, 100));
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
    if (fromOld) SaveConfig();  // carried over: from now on they live in the new place
}

void SaveConfig() {
    FILE* f = nullptr;
    if (_wfopen_s(&f, ConfigPath().c_str(), L"w") != 0 || !f) return;
    fprintf(f, "theme=%s\nclosetotray=%d\noffonclose=%d\nfixdoubled=%d\n", kThemes[g_theme].id,
            g_config.closeToTray ? 1 : 0, g_config.offOnClose ? 1 : 0, g_config.fixDoubled ? 1 : 0);
    fprintf(f, "headphones=%d\nheadphones.copy=%d\nheadphones.device=%s\n", g_config.headphones ? 1 : 0,
            g_config.headphonesCopy ? 1 : 0, loopback::Utf8(g_config.headphonesDevice.c_str()).c_str());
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
            fprintf(f, "pad.%s.smartrumble=%d\npad.%s.smartstrength=%u\n", m.c_str(), d.smartRumble ? 1 : 0, m.c_str(),
                    d.smartStrength);
            fprintf(f, "pad.%s.smartlt=%d\npad.%s.smartrt=%d\n", m.c_str(), d.smartTrigger[0] ? 1 : 0, m.c_str(),
                    d.smartTrigger[1] ? 1 : 0);
            fprintf(f, "pad.%s.ledbattery=%d\n", m.c_str(), d.ledFollowsBattery ? 1 : 0);
            fprintf(f, "pad.%s.rechargeable=%d\n", m.c_str(), d.rechargeable ? 1 : 0);
            fprintf(f, "pad.%s.idleoff=%u\n", m.c_str(), d.idleOffMinutes);
            fprintf(f, "pad.%s.desktop=%d\npad.%s.pointer=%u\n", m.c_str(), d.desktop ? 1 : 0, m.c_str(), d.pointerSpeed);
            fprintf(f, "pad.%s.deadzones=%u,%u,%u,%u,%u,%u,%u,%u\n", m.c_str(), d.stickInner[0], d.stickOuter[0],
                    d.stickInner[1], d.stickOuter[1], d.triggerInner[0], d.triggerOuter[0], d.triggerInner[1],
                    d.triggerOuter[1]);
            fprintf(f, "pad.%s.headphones=%d\npad.%s.hpvolume=%u\npad.%s.sidetone=%u\n", m.c_str(), d.headphones ? 1 : 0,
                    m.c_str(), d.headphoneVolume, m.c_str(), d.sidetone);
        }
        auto md = g_config.models.find(kv.first);
        if (md != g_config.models.end()) fprintf(f, "pad.%s.model=%s\n", m.c_str(), md->second.c_str());
        auto col = g_config.colors.find(kv.first);
        if (col != g_config.colors.end()) fprintf(f, "pad.%s.color=%06X\n", m.c_str(), unsigned(col->second));
    }
    fclose(f);
}

// Makes the user's environment what "Fix doubled controllers" says, at the
// start and when it is ticked or unticked.
void FixDoubled() {
    LSTATUS error = 0;
    switch (sdlgames::Apply(g_config.fixDoubled, &error)) {
    case sdlgames::Result::kAsAsked:
        break;
    case sdlgames::Result::kChanged:
        printf(g_config.fixDoubled
                   ? "Set SDL_JOYSTICK_WGI=0 for your Windows account, so that games built on SDL list each controller "
                     "once. Restart Steam and any open game for it to work.\n"
                   : "Removed SDL_JOYSTICK_WGI from your Windows account. Restart Steam and any open game for it to "
                     "work.\n");
        break;
    case sdlgames::Result::kLeft:
        printf("Games built on SDL may list each controller twice: your Windows account already has its own "
               "SDL_JOYSTICK_WGI, which Oxide leaves as it is.\n");
        break;
    case sdlgames::Result::kFailed:
        printf("SDL_JOYSTICK_WGI could not be changed for your Windows account (error %ld).\n", error);
        break;
    }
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

// a and b mixed (t of the way to b), alpha from a
ImU32 MixU32(ImU32 a, ImU32 b, float t) {
    const ImVec4 x = ImGui::ColorConvertU32ToFloat4(a), y = ImGui::ColorConvertU32ToFloat4(b);
    return ImGui::ColorConvertFloat4ToU32(
        ImVec4(x.x + (y.x - x.x) * t, x.y + (y.y - x.y) * t, x.z + (y.z - x.z) * t, x.w));
}

// Faded into the background, for a controller that is off.
ImU32 Dim(ImU32 c, bool dim) { return dim ? MixU32(c, Col(T().panel), 0.55f) : c; }

float Luma(ImU32 c) {
    const ImVec4 v = ImGui::ColorConvertU32ToFloat4(c);
    return 0.299f * v.x + 0.587f * v.y + 0.114f * v.z;
}

ImU32 Lighter(ImU32 c, float t) { return MixU32(c, IM_COL32(255, 255, 255, 255), t); }
ImU32 Darker(ImU32 c, float t) { return MixU32(c, IM_COL32(0, 0, 0, 255), t); }
ImU32 Faded(ImU32 c, float alpha) {
    return (c & ~IM_COL32_A_MASK) | (ImU32(alpha * 255.0f + 0.5f) << IM_COL32_A_SHIFT);
}

// `ink` if it shows on `ground`; otherwise the theme's label colour, or failing
// that near-white or near-black.
ImU32 Legible(ImU32 ink, ImU32 ground) {
    auto shows = [&](ImU32 c) { return fabsf(Luma(c) - Luma(ground)) >= 0.2f; };
    if (shows(ink)) return ink;
    const ImU32 label = Col(T().padText);
    if (shows(label)) return label;
    return Luma(ground) > 0.5f ? IM_COL32(24, 24, 28, 255) : IM_COL32(246, 246, 248, 255);
}

// The drawing is laid out on a 300 x 212 grid and scaled to the width asked for.
constexpr float kPadW = 300, kPadH = 212;
float PadHeight(float width) { return width * kPadH / kPadW; }

// The parts of the drawing that follow the body's outline, in grid units,
// worked out once. Those given for the right half are mirrored for the left.
struct PadShape {
    std::vector<ImVec2> outline, normal;      // clockwise from the top centre; the outward normal at each point
    std::vector<float> shade, glint;          // how far in the edge shading and the edge highlight reach
    std::vector<ImVec2> shell;                // the back shell that shows past the faceplate, grip to grip
    std::vector<ImVec2> bumper, gloss;        // right bumper, and the highlight along its top
    std::vector<ImVec2> trigger, triggerOut;  // right trigger: where it meets the bumper, and how far it sticks out
};

PadShape BuildPadShape() {
    // The right half of the outline as cubic curves from the top centre to the
    // bottom centre, measured from a photograph of an Xbox One controller.
    static const float kHalf[12][6] = {
        {163, 21.6f, 177, 21.6f, 190, 21.6f},           // flat top between the bumpers
        {194, 21.5f, 196, 17.2f, 203.5f, 16.4f},        // step up onto the bumper
        {212, 15.8f, 232, 21, 244.7f, 30.1f},           // along the bumper
        {247.5f, 33.2f, 251, 41, 258.8f, 51.2f},        // shoulder
        {262, 60, 272, 88, 279.1f, 110.4f},             // down the side
        {283.5f, 124.5f, 288.8f, 146, 288.8f, 166},     // to the widest point of the grip
        {288.8f, 178, 285.5f, 190, 277.3f, 199.2f},     // outside of the grip
        {273.5f, 203, 268.5f, 208.2f, 262.5f, 208.2f},  // round to its lowest point
        {257.5f, 208.2f, 252.5f, 205, 247.3f, 199.2f},  // and up the inside
        {237, 186.5f, 227, 174.5f, 215.5f, 162.2f},     // inner edge of the grip
        {211, 157.6f, 204, 155.6f, 191.4f, 155.5f},     // corner into the bottom edge
        {177, 155.5f, 164, 155.5f, 150, 155.5f},        // flat bottom to the centre
    };
    constexpr int kN = 12;  // points along each curve
    auto cubic = [](ImVec2 p, const float* c, float t) {
        const float u = 1 - t;
        return ImVec2(u * u * u * p.x + 3 * u * u * t * c[0] + 3 * u * t * t * c[2] + t * t * t * c[4],
                      u * u * u * p.y + 3 * u * u * t * c[1] + 3 * u * t * t * c[3] + t * t * t * c[5]);
    };
    auto mirror = [](ImVec2 p) { return ImVec2(kPadW - p.x, p.y); };
    auto length = [](ImVec2 v) { return sqrtf(v.x * v.x + v.y * v.y); };

    PadShape s;
    std::vector<ImVec2>& o = s.outline;
    ImVec2 from(150, 21.6f);
    o.push_back(from);
    for (const auto& c : kHalf) {
        for (int i = 1; i <= kN; ++i) o.push_back(cubic(from, c, float(i) / kN));
        from = ImVec2(c[4], c[5]);
    }
    const int half = int(o.size()) - 1;  // the bottom centre
    for (int i = half - 1; i >= 1; --i) o.push_back(mirror(o[i]));
    const int n = int(o.size());

    // Outward normals, and how tightly the outline turns (the grip tips).
    std::vector<float> radius(n);
    s.normal.resize(n);
    for (int i = 0; i < n; ++i) {
        const ImVec2 a = o[(i + n - 1) % n], b = o[(i + 1) % n], q = o[i];
        const ImVec2 along(b.x - a.x, b.y - a.y), in(q.x - a.x, q.y - a.y), out(b.x - q.x, b.y - q.y);
        s.normal[i] = ImVec2(along.y / length(along), -along.x / length(along));
        const float turn = asinf(std::clamp((in.x * out.y - in.y * out.x) / (length(in) * length(out)), -1.0f, 1.0f));
        radius[i] = turn > 1e-3f ? (length(in) + length(out)) / 2 / turn : 1e6f;
    }

    // Shading along the edges that face away from the light (upper left), and a
    // highlight along those that face it. Each is kept clear of tight curves,
    // where it would fold over itself, and smoothed.
    auto band = [&](float reach, float sign) {
        std::vector<float> w(n), c(n);
        for (int i = 0; i < n; ++i) {
            const float away = sign * (s.normal[i].x * 0.45f + s.normal[i].y * 0.89f);
            const bool underBumper = sign < 0 && o[i].y < 24;  // the bumpers and top strip cover the top edge
            w[i] = away > 0 && !underBumper ? reach * powf(away, 0.8f) : 0;
        }
        for (int i = 0; i < n; ++i) {
            float r = 1e6f;
            for (int d = -3; d <= 3; ++d) r = std::min(r, radius[(i + d + n) % n]);
            c[i] = std::min(w[i], 0.7f * r);
        }
        for (int pass = 0; pass < 2; ++pass) {
            w = c;
            for (int i = 0; i < n; ++i) {
                float sum = 0;
                for (int d = -3; d <= 3; ++d) sum += w[(i + d + n) % n];
                c[i] = sum / 7;
            }
        }
        return c;
    };
    s.shade = band(13, 1);
    s.glint = band(5.5f, -1);

    // The back shell. The faceplate's edge is a thin line in from the outline
    // along the bottom, then runs straight to the lowest point of each grip; the
    // shell is what shows between that edge and the outline. The straight run
    // leaves the line where it just touches it, so the two join smoothly.
    const int tip = 8 * kN, corner = 11 * kN;
    auto inset = [&](int i) { return ImVec2(o[i].x - s.normal[i].x * 1.5f, o[i].y - s.normal[i].y * 1.5f); };
    int touch = tip + 8;
    float steepest = 1e9f;
    for (int i = tip + 8; i < corner; ++i) {
        const ImVec2 q = inset(i);
        const float slope = (o[tip].x - q.x) / (o[tip].y - q.y);
        if (slope < steepest) {
            steepest = slope;
            touch = i;
        }
    }
    for (int i = tip; i <= half; ++i) s.shell.push_back(o[i]);
    for (int i = half - 1; i >= tip; --i) s.shell.push_back(mirror(o[i]));
    for (int i = touch; i <= half; ++i) s.shell.push_back(mirror(inset(i)));
    for (int i = half - 1; i >= touch; --i) s.shell.push_back(inset(i));

    // The bumper: the outline from the flat top round to the shoulder, and back
    // along its lower edge.
    static const float kUnder[6] = {214, 25.6f, 234, 27.5f, 248, 37};
    for (int i = kN; i <= 4 * kN && o[i].y <= 36.7f; ++i) s.bumper.push_back(o[i]);
    for (int i = 10; i >= 0; --i) s.bumper.push_back(cubic(ImVec2(190, 26.4f), kUnder, float(i) / 10));
    for (int i = kN + 3; i <= 4 * kN && o[i].y <= 32; ++i) s.gloss.push_back(ImVec2(o[i].x, o[i].y + 1.7f));

    // The trigger: a fin behind the bumper, tallest toward its inner end.
    std::vector<int> at;
    for (int i = kN; i <= 4 * kN; ++i)
        if (o[i].x >= 197 && o[i].x <= 244) at.push_back(i);
    for (size_t j = 0; j < at.size(); ++j) {
        const float u = float(j) / float(at.size() - 1);
        const float w = 8 * powf(std::min({1.0f, u / 0.22f, (1 - u) / 0.4f}), 0.6f);
        s.trigger.push_back(o[at[j]]);
        s.triggerOut.push_back(ImVec2(s.normal[at[j]].x * w, s.normal[at[j]].y * w));
    }
    return s;
}

// Our own drawing of an Xbox One controller (no logo, and not Microsoft's
// artwork), scaled to `width` with its top left at `o`. `color` is the body
// colour chosen in Customize; with none (0) the theme colours every part, and
// with one the other parts take shades of it. Labels are left off when it is
// drawn small.
void DrawPadAt(ImDrawList* dl, ImVec2 o, const PadState& s, float width, bool live, ImU32 color = 0) {
    static const PadShape shape = BuildPadShape();
    const Theme& t = T();
    const float k = width / kPadW;
    const bool labels = k >= 0.45f, dim = !live;
    auto P = [&](float x, float y) { return ImVec2(o.x + x * k, o.y + y * k); };
    auto on = [&](uint16_t bit) { return (s.buttons & bit) != 0; };

    // The body; the dark parts (bumpers, stick bases, face buttons, back
    // shell); the sticks and D-pad; the outline; and anything pressed.
    const ImU32 bodyFull = color ? color : Col(t.padBody);
    const bool darkBody = Luma(bodyFull) < 0.3f;
    const ImU32 partsFull = color ? MixU32(Darker(color, 0.7f), IM_COL32(8, 10, 16, 255), 0.3f) : Col(t.padWell);
    const ImU32 capFull = color ? Lighter(color, darkBody ? 0.1f : 0.05f) : Col(t.padIdle);
    const ImU32 rimFull = color ? (darkBody ? Lighter(color, 0.28f) : Darker(color, 0.5f)) : Col(t.padEdge);
    const ImU32 seamFull = darkBody ? Lighter(bodyFull, 0.16f) : Darker(bodyFull, 0.3f);
    ImU32 hotFull = Col(t.padHot);
    if (color) {  // pressed has to stand out from a body of any colour
        const ImVec4 a = ImGui::ColorConvertU32ToFloat4(hotFull), b = ImGui::ColorConvertU32ToFloat4(color);
        if (sqrtf((a.x - b.x) * (a.x - b.x) + (a.y - b.y) * (a.y - b.y) + (a.z - b.z) * (a.z - b.z)) < 0.51f)
            hotFull = Luma(color) > 0.6f ? Darker(hotFull, 0.3f) : Lighter(hotFull, 0.6f);
    }
    const float fade = dim ? 0.45f : 1.0f;  // shadows and highlights fade with a controller that is off
    auto D = [&](ImU32 c) { return Dim(c, dim); };
    auto black = [&](float a) { return IM_COL32(0, 0, 0, int(a * fade * 255.0f + 0.5f)); };
    auto white = [&](float a) { return IM_COL32(255, 255, 255, int(a * fade * 255.0f + 0.5f)); };
    const ImU32 body = D(bodyFull), parts = D(partsFull), cap = D(capFull), rim = D(rimFull), hot = D(hotFull);
    const ImU32 partsLit = D(Lighter(partsFull, 0.26f)), partsEdge = D(Lighter(partsFull, 0.2f));
    const ImU32 capLit = D(Lighter(capFull, 0.16f)), capShade = D(Darker(capFull, 0.14f));

    // A shape from grid points (clockwise, as the fills need), or its mirror image.
    auto path = [&](const std::vector<ImVec2>& pts, bool mirrored) {
        dl->PathClear();
        if (!mirrored)
            for (const ImVec2& p : pts) dl->PathLineTo(P(p.x, p.y));
        else
            for (size_t i = pts.size(); i-- > 0;) dl->PathLineTo(P(kPadW - pts[i].x, pts[i].y));
    };
    // Recolours everything drawn since `first` as a gradient from a to b.
    auto gradient = [&](int first, ImVec2 a, ImVec2 b, ImU32 ca, ImU32 cb) {
        ImGui::ShadeVertsLinearColorGradientKeepAlpha(dl, first, dl->VtxBuffer.Size, a, b, ca, cb);
    };
    auto disc = [&](float cx, float cy, float r, ImU32 top, ImU32 bottom, int segments) {
        const int first = dl->VtxBuffer.Size;
        dl->AddCircleFilled(P(cx, cy), r * k, top, segments);
        if (top != bottom) gradient(first, P(cx, cy - r), P(cx, cy + r), top, bottom);
    };
    // A short highlight round the upper left of a dome.
    auto gleam = [&](float cx, float cy, float r, ImU32 col, float thick) {
        dl->PathArcTo(P(cx, cy), r * k, -2.763f, -1.370f, 8);
        dl->PathStroke(col, thick * k);
    };
    // A band along the body's edge that fades out toward the middle.
    auto edgeBand = [&](const std::vector<float>& reach, ImU32 atEdge) {
        const ImU32 clear = atEdge & ~IM_COL32_A_MASK;
        const ImVec2 uv = ImGui::GetFontTexUvWhitePixel();
        const int n = int(shape.outline.size());
        for (int i = 0; i < n; ++i) {
            const int j = (i + 1) % n;
            if (reach[i] < 0.05f && reach[j] < 0.05f) continue;
            const ImVec2 a = shape.outline[i], b = shape.outline[j], na = shape.normal[i], nb = shape.normal[j];
            dl->PrimReserve(6, 4);
            const ImDrawIdx v = ImDrawIdx(dl->_VtxCurrentIdx);
            for (int corner : {0, 1, 2, 0, 2, 3}) dl->PrimWriteIdx(ImDrawIdx(v + corner));
            dl->PrimWriteVtx(P(a.x, a.y), uv, atEdge);
            dl->PrimWriteVtx(P(b.x, b.y), uv, atEdge);
            dl->PrimWriteVtx(P(b.x - nb.x * reach[j], b.y - nb.y * reach[j]), uv, clear);
            dl->PrimWriteVtx(P(a.x - na.x * reach[i], a.y - na.y * reach[i]), uv, clear);
        }
    };

    // triggers: fins behind the bumpers, filling outward with the pull
    std::vector<ImVec2> fin;
    for (int side = 0; side < 2; ++side) {
        const float pull = float(side ? s.rt : s.lt) / 1023.0f;
        auto finPath = [&](float f) {
            const size_t m = shape.trigger.size();
            fin.clear();
            for (size_t i = 0; i < m; ++i)
                fin.push_back(ImVec2(shape.trigger[i].x + shape.triggerOut[i].x * f,
                                     shape.trigger[i].y + shape.triggerOut[i].y * f));
            for (size_t i = m - 1; i-- > 1;) fin.push_back(shape.trigger[i]);
            path(fin, side == 0);
        };
        const int first = dl->VtxBuffer.Size;
        finPath(1);
        dl->PathFillConcave(parts);
        gradient(first, P(0, 8), P(0, 30), D(Lighter(partsFull, 0.3f)), D(Darker(partsFull, 0.2f)));
        if (pull > 0.004f) {
            finPath(pull);
            dl->PathFillConcave(hot);
        }
        finPath(1);
        dl->PathStroke(rim, 0.9f * k, ImDrawFlags_Closed);
    }

    // body: lit from the upper left, with the back shell showing along the
    // bottom and the two creases either side of the Xbox button
    int first = dl->VtxBuffer.Size;
    path(shape.outline, false);
    dl->PathFillConcave(body);
    gradient(first, P(11, 16), P(289, 208), D(Lighter(bodyFull, 0.13f)), D(Darker(bodyFull, 0.2f)));
    edgeBand(shape.shade, black(0.3f));
    edgeBand(shape.glint, white(0.2f));
    path(shape.shell, false);
    dl->PathFillConcave(parts);
    for (int side = 0; side < 2; ++side) {
        auto X = [&](float x) { return side ? x : kPadW - x; };
        for (int lit = 0; lit < 2; ++lit) {  // a dark line with a light one just under it
            const float y = float(lit);
            dl->AddBezierCubic(P(X(198.8f), 26.8f + y), P(X(194), 34 + y), P(X(186), 43 + y), P(X(179.2f), 48.4f + y),
                               lit ? white(0.13f) : black(0.2f), (lit ? 0.8f : 1.0f) * k);
        }
    }

    // the strip between the bumpers, the bumpers, then the outline over it all
    dl->AddRectFilled(P(110, 21.6f), P(190, 26.4f), parts);
    for (int side = 0; side < 2; ++side) {
        const bool pressed = on(side ? kBtnRB : kBtnLB);
        first = dl->VtxBuffer.Size;
        path(shape.bumper, side == 0);
        dl->PathFillConcave(pressed ? hot : parts);
        if (!pressed) gradient(first, P(0, 16), P(0, 37), partsLit, parts);
        path(shape.bumper, side == 0);
        dl->PathStroke(D(seamFull), 0.6f * k, ImDrawFlags_Closed);
        path(shape.gloss, side == 0);
        dl->PathStroke(white(pressed ? 0.6f : 0.34f), 1.1f * k);
    }
    path(shape.outline, false);
    dl->PathStroke(rim, 0.9f * k, ImDrawFlags_Closed);

    // sticks: a dark base ring with the cap centred in it at rest; the cap
    // moves with the stick and lights when clicked
    auto stick = [&](float cx0, float cy0, int16_t x, int16_t y, bool click) {
        const float cx = cx0 + float(x) / 32768.0f * 6.0f, cy = cy0 - float(y) / 32768.0f * 6.0f;
        dl->AddCircleFilled(P(cx0, cy0), 19.8f * k, black(0.14f), 40);
        dl->AddCircleFilled(P(cx0, cy0), 17.8f * k, parts, 40);
        dl->AddCircle(P(cx0, cy0), 17.8f * k, partsEdge, 40, 0.7f * k);
        if (click) {
            disc(cx, cy, 15.6f, hot, hot, 40);
        } else {
            disc(cx, cy, 15.6f, capLit, capShade, 40);
        }
        dl->AddCircle(P(cx, cy), 15.6f * k, D(Darker(click ? hotFull : capFull, 0.45f)), 40, 0.6f * k);
        dl->AddCircle(P(cx, cy), 12.6f * k, white(0.16f), 40, 1.1f * k);
        if (click) {
            disc(cx, cy, 9.5f, D(Darker(hotFull, 0.16f)), D(Darker(hotFull, 0.16f)), 32);
        } else {
            disc(cx, cy, 9.5f, D(Darker(capFull, 0.26f)), D(Lighter(capFull, 0.03f)), 32);  // dished
        }
        gleam(cx, cy, 14, white(0.28f), 1);
    };
    stick(77.8f, 70, s.lx, s.ly, on(kBtnLS));
    stick(187.2f, 113.3f, s.rx, s.ry, on(kBtnRS));

    // D-pad: a plus with rounded ends and filleted inside corners, grown by
    // `grow` all round and moved by (ox, oy)
    const float dx = 112.8f, dy = 115.9f, arm = 5, reach = 19;
    auto plus = [&](float grow, float ox, float oy) {
        const float a = arm + grow, r = reach + grow, fillet = std::max(0.0f, 1.8f - grow), quarter = 1.5707963f;
        dl->PathClear();
        for (int q = 0; q < 4; ++q) {  // the up arm, then the same turned to the right, down and left
            auto X = [&](float x, float y) {
                const float rx = q == 0 ? x : q == 1 ? -y : q == 2 ? -x : y;
                const float ry = q == 0 ? y : q == 1 ? x : q == 2 ? -y : -x;
                return P(dx + ox + rx, dy + oy + ry);
            };
            const float turn = float(q) * quarter;
            if (fillet > 0.05f)
                dl->PathArcTo(X(-a - fillet, -a - fillet), fillet * k, turn + quarter, turn, 4);
            else
                dl->PathLineTo(X(-a, -a));
            dl->PathArcTo(X(-a + grow, -r + grow), grow * k, turn + 2 * quarter, turn + 3 * quarter, 4);
            dl->PathArcTo(X(a - grow, -r + grow), grow * k, turn + 3 * quarter, turn + 4 * quarter, 4);
        }
    };
    dl->AddCircleFilled(P(dx, dy), 23.5f * k, black(0.13f), 40);
    plus(1.2f, 1.0f, 2.4f);  // its shadow
    dl->PathFillConcave(black(0.3f));
    plus(2.1f, 0, 0);  // the dark groove round it
    dl->PathFillConcave(parts);
    first = dl->VtxBuffer.Size;
    plus(0.8f, 0, 0);
    dl->PathFillConcave(cap);
    gradient(first, P(dx, dy - reach), P(dx, dy + reach), capLit, capShade);
    if (on(kBtnUp)) dl->AddRectFilled(P(dx - arm, dy - reach), P(dx + arm, dy - arm), hot, 1.5f * k);
    if (on(kBtnDown)) dl->AddRectFilled(P(dx - arm, dy + arm), P(dx + arm, dy + reach), hot, 1.5f * k);
    if (on(kBtnLeft)) dl->AddRectFilled(P(dx - reach, dy - arm), P(dx - arm, dy + arm), hot, 1.5f * k);
    if (on(kBtnRight)) dl->AddRectFilled(P(dx + arm, dy - arm), P(dx + reach, dy + arm), hot, 1.5f * k);
    dl->AddLine(P(dx - arm + 0.8f, dy - reach + 0.9f), P(dx + arm - 0.8f, dy - reach + 0.9f), white(0.22f), 0.9f * k);
    dl->AddLine(P(dx - reach + 0.9f, dy - arm + 0.9f), P(dx - arm - 0.1f, dy - arm + 0.9f), white(0.22f), 0.9f * k);
    dl->AddLine(P(dx + arm + 0.2f, dy - arm + 0.9f), P(dx + reach - 0.8f, dy - arm + 0.9f), white(0.22f), 0.9f * k);
    dl->AddCircleFilled(P(dx, dy), arm * 0.56f * k, D(Darker(capFull, 0.12f)), 16);

    // face buttons: dark domes with the theme's colour in the letter (or the
    // PlayStation shape); pressed, the dome takes the colour
    auto face = [&](float cx, float cy, bool b, int i, const char* label) {
        const ImU32 colFull = Col(t.face[i]), col = D(colFull);
        const ImVec2 c = P(cx, cy);
        if (b) dl->AddCircle(c, 13 * k, Faded(col, 0.3f * fade), 32, 2.4f * k);
        dl->AddCircleFilled(P(cx + 1, cy + 2.3f), 10.3f * k, black(0.34f), 32);
        if (b) {
            disc(cx, cy, 10, col, col, 32);
        } else {
            disc(cx, cy, 10, partsLit, parts, 32);
        }
        dl->AddCircle(c, 10 * k, b ? D(Lighter(colFull, 0.3f)) : D(Lighter(partsFull, 0.18f)), 32, 0.7f * k);
        gleam(cx, cy, 7.6f, white(b ? 0.55f : 0.3f), 1.2f);
        if (!labels) return;
        const ImU32 ink = D(b ? Darker(colFull, 0.78f) : Legible(colFull, partsFull));
        if (t.glyphs == Glyphs::kLetters) {
            const float size = 13 * k, bold = size * 0.04f;  // drawn twice, a little apart, to thicken it
            const ImVec2 box = ImGui::GetFont()->CalcTextSizeA(size, FLT_MAX, 0.0f, label);
            const ImVec2 at(c.x - (box.x + bold) / 2, c.y - box.y / 2 - size * 0.06f);
            dl->AddText(ImGui::GetFont(), size, at, ink, label);
            dl->AddText(ImGui::GetFont(), size, ImVec2(at.x + bold, at.y), ink, label);
            return;
        }
        const float r = 4.8f * k, w = 1.6f * k;
        switch (i) {
        case 0:  // cross
            dl->AddLine(ImVec2(c.x - r, c.y - r), ImVec2(c.x + r, c.y + r), ink, w);
            dl->AddLine(ImVec2(c.x - r, c.y + r), ImVec2(c.x + r, c.y - r), ink, w);
            break;
        case 1:  // circle
            dl->AddCircle(c, r, ink, 20, w);
            break;
        case 2:  // square
            dl->AddRect(ImVec2(c.x - r * 0.85f, c.y - r * 0.85f), ImVec2(c.x + r * 0.85f, c.y + r * 0.85f), ink, 0, w);
            break;
        default:  // triangle
            dl->AddTriangle(ImVec2(c.x, c.y - r * 1.1f), ImVec2(c.x + r, c.y + r * 0.7f), ImVec2(c.x - r, c.y + r * 0.7f),
                            ink, w);
            break;
        }
    };
    face(222.2f, 89.7f, on(kBtnA), 0, "A");
    face(241.1f, 70.8f, on(kBtnB), 1, "B");
    face(203.3f, 70.8f, on(kBtnX), 2, "X");
    face(222.2f, 51.9f, on(kBtnY), 3, "Y");

    // view (two windows) and menu (three lines)
    for (int side = 0; side < 2; ++side) {
        const float cx = side ? 171.1f : 128.9f, cy = 70.6f;
        const bool b = on(side ? kBtnMenu : kBtnView);
        dl->AddCircleFilled(P(cx + 0.6f, cy + 1.5f), 6.2f * k, black(0.3f), 20);
        if (b) {
            disc(cx, cy, 5.9f, hot, hot, 20);
        } else {
            disc(cx, cy, 5.9f, capLit, capShade, 20);
        }
        dl->AddCircle(P(cx, cy), 5.9f * k, parts, 20, 1.3f * k);
        if (!labels) continue;
        const ImU32 ink = D(b ? Darker(hotFull, 0.65f) : Legible(partsFull, capFull));
        if (side) {
            for (int row = -1; row <= 1; ++row)
                dl->AddLine(P(cx - 2.6f, cy + 2.1f * float(row)), P(cx + 2.6f, cy + 2.1f * float(row)), ink, 0.8f * k);
        } else {
            dl->AddRect(P(cx - 2.9f, cy - 2.6f), P(cx + 1.0f, cy + 0.9f), ink, 0.6f * k, 0.8f * k);
            dl->AddRect(P(cx - 1.0f, cy - 0.9f), P(cx + 2.9f, cy + 2.6f), ink, 0.6f * k, 0.8f * k);
        }
    }

    // the Xbox button: it lights white, or in the pressed colour on a body
    // where white would not show
    const float gx = 150, gy = 41.5f;
    const ImU32 glow = D(Luma(bodyFull) > 0.55f ? hotFull : IM_COL32(246, 246, 248, 255));
    if (s.guide) dl->AddCircle(P(gx, gy), 13.4f * k, Faded(glow, 0.28f * fade), 32, 3 * k);
    dl->AddCircleFilled(P(gx + 0.6f, gy + 1.8f), 10.4f * k, black(0.32f), 32);
    if (s.guide) {
        disc(gx, gy, 10, glow, glow, 32);
    } else {
        disc(gx, gy, 10, partsLit, parts, 32);
    }
    dl->AddCircle(P(gx, gy), 10 * k, s.guide ? white(1) : partsEdge, 32, 0.8f * k);
    if (!s.guide) dl->AddCircle(P(gx, gy), 6.3f * k, partsEdge, 24, 0.9f * k);
    gleam(gx, gy, 7.8f, white(s.guide ? 0.9f : 0.3f), 1.2f);
}

// The same, at the cursor, reserving its space in the current window.
void DrawPad(const PadState& s, float width, bool live, ImU32 color = 0) {
    ImVec2 o = ImGui::GetCursorScreenPos();
    ImGui::Dummy(ImVec2(width, PadHeight(width)));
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
// details), and the newest log line along the bottom, until it fades out.
// ---------------------------------------------------------------------------

static_assert(kSlots == 4, "the slot row is laid out for four slots");

struct Ui {
    std::vector<std::string> log;  // everything printed, newest last
    size_t logSeen = 0;
    ULONGLONG logAt = 0;  // when the newest line came (GetTickCount64)
    bool logOpen = false, logFollow = true;
    size_t connected = 0;  // controllers connected, as last counted (for the title)
    char logFilter[96] = {};
    std::map<Mac, std::array<char, 64>> nameEdits;
    Mac customize = {};          // the controller in the Customize dialog
    bool customizeOpen = false;  // open the dialog this frame
    bool forgetPending = false;
    Mac forget = {};
    XINPUT_STATE xin[XUSER_MAX_COUNT] = {};
    bool xinOn[XUSER_MAX_COUNT] = {};
    ULONGLONG xinAt = 0;  // when those were read (GetTickCount64)
    // The XInput player each slot's virtual pad turned out to be (-1: not known
    // yet), and the controller the slot had when that was worked out.
    int slotPlayer[kSlots] = {-1, -1, -1, -1};
    Mac slotPlayerFor[kSlots] = {};
    std::vector<loopback::OutputDevice> outputs;  // for the headphones' device list, listed when it opens
    bool outputsListed = false;
    loopback::OutputDevice automatic;  // what "Automatic" picks from them (no id: nothing fits)
    std::string automaticWhy;
};

Ui g_ui;

constexpr const char* kPayload = "GIP_CONTROLLER";  // drag and drop: a controller's address
ImU32 TextCol() { return Col(T().text); }
ImU32 MutedCol() { return Col(T().muted); }
ImU32 LiveCol() { return Col(T().live); }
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

void Unassign(int slot) {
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
    // `at`: when reading them began (GetTickCount64).
    void Read(XINPUT_STATE* states, bool* on, ULONGLONG* at) {
        std::lock_guard<std::mutex> lock(mu_);
        memcpy(states, state_, sizeof state_);
        memcpy(on, on_, sizeof on_);
        *at = at_;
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
                at_ = now;
            }
            Sleep(5);
        }
    }
    std::mutex mu_;
    XINPUT_STATE state_[XUSER_MAX_COUNT] = {};
    bool on_[XUSER_MAX_COUNT] = {};
    ULONGLONG at_ = 0;
};

void PollXInput() {
    static XInputPoller* poller = new XInputPoller();  // runs until the process exits; never destroyed
    poller->Read(g_ui.xin, g_ui.xinOn, &g_ui.xinAt);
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
// whose state is exactly what the slot last sent. That only counts once XInput
// shows the pad, and when the slot's report had settled before XInput was read
// (players::kSettleMs) and has not changed since, so `sv` has to be newer than
// the XInput states. Otherwise a controller just turned on or just back at rest
// passes for the other one at rest. Resting sticks are never quite centred, so
// without deadzones this settles almost at once. While it can't tell (two pads
// sending the same thing), the last answer stands.
void MatchPlayers(const std::array<SlotView, kSlots>& sv, bool running) {
    for (int s = 0; s < kSlots; ++s) {
        const SlotView& v = sv[size_t(s)];
        int& player = g_ui.slotPlayer[s];
        if (!running || !v.padActive || v.addr != g_ui.slotPlayerFor[s]) {
            player = -1;
            g_ui.slotPlayerFor[s] = v.addr;
            if (!running || !v.padActive) continue;
        }
        const bool steady = v.shown && v.sentAt + players::kSettleMs <= g_ui.xinAt;
        const PadState sent = FromGip(v.sent, false);  // as sent, deadzones applied
        int found = -1, matches = 0;
        for (int p = 0; p < int(XUSER_MAX_COUNT); ++p)
            if (steady && g_ui.xinOn[p] && SameState(FromXInput(g_ui.xin[p].Gamepad), sent)) {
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

// The XInput players that are none of our slots (another driver's, say), as
// "3, 4". Empty while a slot's own player isn't known: it is one of those left.
std::string OtherPlayers(const std::array<SlotView, kSlots>& sv) {
    unsigned ours = 0;
    for (int s = 0; s < kSlots; ++s) {
        if (g_ui.slotPlayer[s] >= 0)
            ours |= 1u << g_ui.slotPlayer[s];
        else if (sv[size_t(s)].padActive)
            return {};
    }
    std::string others;
    for (int p = 0; p < int(XUSER_MAX_COUNT); ++p)
        if (g_ui.xinOn[p] && !(ours >> p & 1)) others += (others.empty() ? "" : ", ") + std::to_string(p + 1);
    return others;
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

// A closed outline, built point by point in a port's own units.
struct Outline {
    std::vector<ImVec2> pts;
    void To(float x, float y) { pts.push_back(ImVec2(x, y)); }
    // A curve from the last point to (x, y), pulled toward the corner (cx, cy).
    void Curve(float cx, float cy, float x, float y) {
        const ImVec2 a = pts.back();
        for (int i = 1; i <= 6; ++i) {
            const float t = float(i) / 6, s = 1 - t;
            To(s * s * a.x + 2 * s * t * cx + t * t * x, s * s * a.y + 2 * s * t * cy + t * t * y);
        }
    }
    // Part of an ellipse about (cx, cy), from angle a0 to a1 in degrees. 0 points
    // right and 90 down, so rising angles run clockwise on screen.
    void Arc(float cx, float cy, float rx, float ry, float a0, float a1) {
        const int steps = std::max(4, int(fabsf(a1 - a0) / 5));
        for (int i = 0; i <= steps; ++i) {
            const float t = (a0 + (a1 - a0) * float(i) / float(steps)) * 3.14159265f / 180;
            To(cx + rx * cosf(t), cy + ry * sinf(t));
        }
    }
};

Outline RoundRect(float x, float y, float w, float h, float r) {
    Outline o;
    o.Arc(x + w - r, y + r, r, r, -90, 0);
    o.Arc(x + w - r, y + h - r, r, r, 0, 90);
    o.Arc(x + r, y + h - r, r, r, 90, 180);
    o.Arc(x + r, y + r, r, r, 180, 270);
    return o;
}

// A polygon with each corner eased by a curve that starts `radii[i]` back along
// both of its sides (or half a side, if that is shorter).
Outline EasedPolygon(const std::vector<ImVec2>& corners, const std::vector<float>& radii) {
    Outline o;
    const size_t n = corners.size();
    for (size_t i = 0; i < n; ++i) {
        const ImVec2 v = corners[i];
        auto toward = [&](ImVec2 q) {
            const float dx = q.x - v.x, dy = q.y - v.y, len = sqrtf(dx * dx + dy * dy);
            const float t = std::min(radii[i], len / 2) / len;
            return ImVec2(v.x + dx * t, v.y + dy * t);
        };
        const ImVec2 in = toward(corners[(i + n - 1) % n]), out = toward(corners[(i + 1) % n]);
        o.To(in.x, in.y);
        o.Curve(v.x, v.y, out.x, out.y);
    }
    return o;
}

// The outline of port `p`, and in `width` how wide it is drawn in a full-size
// slot (pixels at 100%). Each port is in the units it was measured in:
// millimetres where a connector drawing gave them, otherwise pixels of a
// straight-on photo. As you face the console, y down.
// docs/controller-ports/drafts.py has the same numbers, with the pins, tongues
// and bezels that the app leaves out.
Outline PortOutline(Port p, float* width) {
    const auto dsub = [](float r) {  // wide side up, its ends slanted 10 degrees
        return EasedPolygon({{0, 0}, {16.92f, 0}, {15.445f, 8.36f}, {1.475f, 8.36f}}, {r, r, r, r});
    };
    Outline o;
    switch (p) {
    case Port::kUsbA:
        *width = 96;
        return RoundRect(0, 0, 12.5f, 5.12f, 0.4f);
    case Port::kXbox:  // a pill a little over twice as wide as tall
        *width = 96;
        return RoundRect(0, 0, 2.06f, 1, 0.5f);
    case Port::kUsbC:
        *width = 104;
        return RoundRect(0, 0, 8.34f, 2.56f, 1.28f);
    case Port::kPlayStation:  // flat top, and both lower corners cut away in a wide curve
        *width = 140;
        o.Arc(437, 8, 8, 8, -90, 0);
        o.Arc(403, 43, 42, 48, 0, 90);
        o.Arc(42, 43, 42, 48, 90, 180);
        o.Arc(8, 8, 8, 8, 180, 270);
        return o;
    case Port::kNes:  // upright, its top right corner cut off
        *width = 53.7f;
        return EasedPolygon({{0, 0}, {33, 0}, {63, 35.8f}, {63, 101.7f}, {0, 101.7f}}, {9, 5.4f, 5.4f, 9, 9});
    case Port::kSnes:  // port 1: round end on the left, square end on the right
        *width = 136;
        o.Arc(34.8f, 1, 1, 1, -90, 0);
        o.Arc(34.8f, 8.9f, 1, 1, 0, 90);
        o.Arc(4.95f, 4.95f, 4.95f, 4.95f, 90, 270);
        return o;
    case Port::kN64:  // arched top, flat bottom
        *width = 71;
        o.Arc(37, 37, 37, 37, 180, 360);
        o.Arc(66, 48, 8, 8, 0, 90);
        o.Arc(8, 48, 8, 8, 90, 180);
        return o;
    case Port::kGameCube: {  // a circle of radius 1 about (0, 0), its top cut flat 0.7 above the centre
        const float pi = 3.14159265f, cut = 0.7f, side = asinf(cut);
        const float fillet = 0.154f, bend = 0.16f;  // the corner: along the top, and round the circle
        const float deg = 180 / pi, ex = cosf(side), bx = cosf(side - bend), by = -sinf(side - bend);
        *width = 77.8f;
        o.To(ex - fillet, -cut);
        o.Curve(ex, -cut, bx, by);
        o.Arc(0, 0, 1, 1, (-side + bend) * deg, (pi + side - bend) * deg);
        o.Curve(-ex, -cut, -ex + fillet, -cut);
        return o;
    }
    case Port::kWiiRemote:  // the notch is on the Remote's button side
        *width = 95.3f;
        return EasedPolygon({{0, 0}, {95, 0}, {105, 25}, {165, 25}, {175, 0}, {270, 0}, {270, 155}, {0, 155}},
                            {22, 6, 6, 6, 6, 22, 22, 22});
    case Port::kGameBoyLink:  // both lower corners cut off
        *width = 90;
        return EasedPolygon({{0, 0}, {100, 0}, {100, 36.5f}, {86, 50}, {14, 50}, {0, 36.5f}}, {3, 3, 2, 2, 2, 2});
    case Port::kDSubRounded:
        *width = 96;
        return dsub(2.0f);
    case Port::kDSubSquare:
        *width = 96;
        return dsub(0.9f);
    case Port::kDreamcast:  // flat top, straight sides, round bottom
        *width = 70.4f;
        o.Arc(162, 18, 18, 18, -90, 0);
        o.Arc(90, 87, 90, 65, 0, 180);
        o.Arc(18, 18, 18, 18, 180, 270);
        return o;
    }
    return {};
}

// An empty slot: the dashed outline of the controller port of the theme's
// console, centred in the w x h box at `o`.
void DrawPort(ImDrawList* dl, ImVec2 o, float w, float h, float u) {
    float width = 0;
    const Outline outline = PortOutline(T().port, &width);
    if (outline.pts.empty()) return;
    ImVec2 lo = outline.pts[0], hi = lo;
    for (const ImVec2& p : outline.pts) {
        lo = ImVec2(std::min(lo.x, p.x), std::min(lo.y, p.y));
        hi = ImVec2(std::max(hi.x, p.x), std::max(hi.y, p.y));
    }
    const float k = width * (w / 190) / (hi.x - lo.x);  // a full-size slot's drawing is 190 wide at 100%
    const ImVec2 origin(o.x + w / 2 - (lo.x + hi.x) / 2 * k, o.y + h / 2 - (lo.y + hi.y) / 2 * k);
    std::vector<ImVec2> pts;
    pts.reserve(outline.pts.size());
    for (const ImVec2& p : outline.pts) pts.push_back(ImVec2(origin.x + p.x * k, origin.y + p.y * k));
    DashedPolyline(dl, pts, Col(Mix(T().card, T().muted, 0.5f)), 4.8f * u, 9 * u, 6 * u);  // closing it draws the last side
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
    return PadHeight(SlotPadWidth(w)) + 2 * u + lh + 4 * u + lh;
}

void DrawSlotCard(int i, const SlotView& v, bool running, ImVec2 size) {
    const float u = U();
    Slot& cfg = g_config.slots[size_t(i)];
    const bool live = running && v.padActive && v.wcid, kept = running && v.padActive && !v.wcid;
    const int player = g_ui.slotPlayer[i];
    const char* state = !cfg.assigned ? "Empty"
                        : !running    ? "Driver stopped"
                        : live        ? "Live"
                        : kept        ? "Kept, waiting"
                                      : "Waiting for controller";
    ImGui::PushID(i);
    ImGui::PushStyleColor(ImGuiCol_ChildBg, Vec(T().card));
    ImGui::PushStyleColor(ImGuiCol_Border, Vec(cfg.assigned ? Mix(T().border, T().live, 0.45f) : T().border));
    ImGui::BeginChild("slot", size, ImGuiChildFlags_Borders,
                      ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoScrollWithMouse);
    ImDrawList* dl = ImGui::GetWindowDrawList();
    ImGui::Text("Slot %d", i + 1);
    ImGui::SameLine();
    ImGui::SetCursorPosX(ImGui::GetCursorPosX() +
                         std::max(0.0f, ImGui::GetContentRegionAvail().x - ImGui::CalcTextSize(state).x));
    if (live)
        ImGui::TextColored(ImGui::ColorConvertU32ToFloat4(LiveCol()), "%s", state);
    else
        ImGui::TextDisabled("%s", state);

    const float w = ImGui::GetContentRegionAvail().x, lh = ImGui::GetTextLineHeight();
    const float padW = SlotPadWidth(w), padH = PadHeight(padW);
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
    if (hovered && running && v.padActive && !seen && !ImGui::GetDragDropPayload())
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
    else if (running && v.padActive)
        snprintf(label, sizeof label, "XInput player not found yet");
    else
        snprintf(label, sizeof label, "No virtual pad");
    DrawTextCentered(dl, p0.x, w, y, label, seen ? LiveCol() : MutedCol());
    y += lh + 4 * u;
    DrawTextCentered(dl, p0.x, w, y, cfg.assigned ? DisplayName(cfg.addr).c_str() : "Drop a controller here",
                     cfg.assigned ? TextCol() : MutedCol());

    if (cfg.assigned) {
        const ImGuiStyle& st = ImGui::GetStyle();
        float rowW = ImGui::GetFrameHeight() + st.ItemInnerSpacing.x + ImGui::CalcTextSize("Keep").x + st.ItemSpacing.x +
                     ImGui::CalcTextSize("Unassign").x + st.FramePadding.x * 2;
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
        if (ImGui::Button("Unassign")) Unassign(i);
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

void DrawSlots(const RadioView& rv, const std::array<SlotView, kSlots>& sv, bool running) {
    const ImGuiStyle& st = ImGui::GetStyle();
    ImGui::SeparatorText("Virtual slots");
    const float width = ColumnWidth(), left = ColumnLeft(width);
    ImGui::SetCursorPosX(left);
    ImGui::AlignTextToFramePadding();
    if (running && rv.padsFreeing) {
        ImGui::TextColored(Vec(T().info), "Freeing an old virtual pad, so every game sees the new ones...");
    } else if (running && rv.padsBlocked) {
        ImGui::TextColored(Vec(T().warn), "Only some games see the pads: another program holds an old one.");
        if (ImGui::IsItemHovered())
            ImGui::SetTooltip("The log lists the programs that hold a device that is gone. Close them, then press\n"
                              "Recreate pads in slot order, or quit Oxide and start it again.\n"
                              "Restarting Windows clears it too.");
    } else {
        ImGui::TextDisabled("Drag a controller onto a slot to plug it in, or from one slot to another to swap them.");
    }
    const std::string others = OtherPlayers(sv);
    if (!others.empty()) {
        ImGui::SameLine();
        ImGui::TextDisabled("  Other XInput players: %s", others.c_str());
    }
    const char* rebuild = "Recreate pads in slot order";
    ImGui::SameLine();
    ImGui::SetCursorPosX(std::max(ImGui::GetCursorPosX(),
                                  left + width - ImGui::CalcTextSize(rebuild).x - st.FramePadding.x * 2));
    ImGui::BeginDisabled(!running);
    if (ImGui::Button(rebuild)) g_driver.Post([](Radio& r) { r.RebuildPads(); });
    ImGui::EndDisabled();
    if (ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled))
        ImGui::SetTooltip("Slot 1 is player 1, slot 2 is player 2, and so on. This is only needed if another\n"
                          "controller had a slot's number and is gone: it makes the virtual controllers again.");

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

// A controller's battery, from its GIP status byte and its battery profile
// (tools/gipdongle/battery.h). It reports one of four levels, no more. Until the
// profile has learned how long they last, `fill` is what MS-GIPUSB
// (3.1.5.5.2.2.1) says they mean: under 2 hours left, about 25%, about half, and
// close to full. Critical can be the last minutes (tools/gipdongle/README.md,
// "Battery levels").
struct Battery {
    bool known = false;    // it has reported
    bool present = false;  // false on its cable without batteries, where the level always says critical
    int level = 0;         // 0 critical, 1 low, 2 medium, 3 full
    float fill = 0;
    std::string text;  // "AA batteries: low", or "AA batteries: 70%, about 14 h left"
};

// How much longer, as roughly as it is known.
std::string TimeLeft(double seconds) {
    char b[48];
    const double h = seconds / 3600;
    if (h >= 3)
        snprintf(b, sizeof b, "about %.0f h left", h);
    else if (h >= 1.5)
        snprintf(b, sizeof b, "about %g h left", std::round(h * 2) / 2);
    else if (seconds >= 600)
        snprintf(b, sizeof b, "about %.0f min left", std::round(seconds / 600) * 10);
    else
        return "a few minutes left";
    return b;
}

Battery BatteryOf(const ControllerView* c) {
    static const char* kType[] = {"", "AA batteries", "Battery kit", "Unknown battery"};
    static const char* kLevel[] = {"critical", "low", "medium", "full"};
    Battery b;
    if (!c || c->status < 0) return b;
    const int type = (c->status >> 2) & 3;
    const auto s = g_config.settings.find(c->addr);
    const ControllerSettings& set = s != g_config.settings.end() ? s->second : ControllerSettings{};
    b.known = true;
    b.present = type != 0;
    const battery::Estimate& e = c->battery;
    const bool nimh = type == 1 && (set.rechargeable || (e.known && e.rechargeable));
    b.level = e.known ? e.level : BatteryLevel(set, c->status);
    b.fill = float(e.known ? e.fill : battery::kLevelFill[b.level]);
    b.text = std::string(nimh ? "Rechargeable AAs" : kType[type]) + ": ";
    if (e.learned) {
        const double percent = e.fill * 100;  // in fives, and in ones near the end
        b.text += std::to_string(std::max(1, int(percent >= 10 ? std::round(percent / 5) * 5 : std::round(percent)))) + "%";
    } else {
        b.text += kLevel[b.level];
    }
    if (e.secondsLeft >= 0) b.text += ", " + TimeLeft(e.secondsLeft);
    return b;
}

// Red at critical, in every theme; otherwise the theme's colour for working.
uint32_t BatteryRgb(const Battery& b) { return b.level ? T().live : T().light ? 0xC8181E : 0xFF453A; }

// How bright the battery is at critical: a pulse a little under once a second.
float BatteryFlash() { return 0.58f + 0.42f * float(cos(ImGui::GetTime() * 2 * 3.14159265 / 1.1)); }

// A small battery lying on its side, `size` with its tip: as full as its level,
// and flashing red at critical.
void DrawBatteryIcon(ImDrawList* dl, ImVec2 p, ImVec2 size, const Battery& b) {
    const float u = U(), line = std::max(1.0f, std::floor(1.5f * u)), tip = std::max(2.0f, std::floor(2.5f * u));
    const float a = b.level ? 1.0f : BatteryFlash();
    const ImU32 fill = ImGui::GetColorU32(Vec(BatteryRgb(b), a));
    const ImU32 edge = b.level ? MutedCol() : fill;
    p = ImVec2(std::floor(p.x), std::floor(p.y));
    const ImVec2 q(p.x + std::floor(size.x) - tip, p.y + std::floor(size.y));
    const float round = std::min(T().rounding, 3.0f) * u;
    dl->AddRect(p, q, edge, round, line);  // ImGui draws the whole line inside the box
    const float h = std::floor((q.y - p.y) * 0.25f);
    dl->AddRectFilled(ImVec2(q.x, p.y + h), ImVec2(q.x + tip, q.y - h), edge, round, ImDrawFlags_RoundCornersRight);
    const float gap = line + std::max(1.0f, std::floor(u));
    const float room = q.x - p.x - gap * 2, w = std::max(std::floor(2.5f * u), std::floor(room * b.fill));
    dl->AddRectFilled(ImVec2(p.x + gap, p.y + gap), ImVec2(p.x + gap + w, q.y - gap), fill, round * 0.4f);
}

// Headphones, drawn: a headband arc and two ear cups.
void DrawHeadsetIcon(ImDrawList* dl, ImVec2 c, float r, ImU32 col) {
    const float t = std::max(1.5f, r * 0.18f);
    dl->PathArcTo(ImVec2(c.x, c.y + r * 0.15f), r * 0.8f, 3.14159265f, 2 * 3.14159265f, 16);
    dl->PathStroke(col, 0, t);
    const ImVec2 cup(r * 0.36f, r * 0.62f);
    dl->AddRectFilled(ImVec2(c.x - r * 0.8f - cup.x / 2, c.y + r * 0.05f), ImVec2(c.x - r * 0.8f + cup.x / 2, c.y + r * 0.05f + cup.y),
                      col, r * 0.12f);
    dl->AddRectFilled(ImVec2(c.x + r * 0.8f - cup.x / 2, c.y + r * 0.05f), ImVec2(c.x + r * 0.8f + cup.x / 2, c.y + r * 0.05f + cup.y),
                      col, r * 0.12f);
}

// One gear. `root` (where the teeth start) and `hole` are fractions of its
// outer radius r, and `base` and `tip` the teeth's widths there and at their
// ends, of the room each has. One tooth points in the direction `toward`.
struct Gear {
    int teeth;
    float root, hole, base, tip;
};
void DrawGear(ImDrawList* dl, ImVec2 c, float r, const Gear& g, float toward, ImU32 col) {
    const float step = 2 * 3.14159265f / float(g.teeth);
    auto at = [&](float out, float angle) { return ImVec2(c.x + out * r * cosf(angle), c.y + out * r * sinf(angle)); };
    dl->AddCircle(c, g.root * r, col, 48, (g.root - g.hole) * r);  // ImGui draws the whole line inside the radius
    const float in = (g.root + g.hole) / 2;  // the teeth start inside the ring, so that no seam shows
    for (int i = 0; i < g.teeth; ++i) {
        const float a = toward + float(i) * step, b = g.base * step / 2, t = g.tip * step / 2;
        const ImVec2 tooth[] = {at(in, a - b), at(g.root, a - b), at(1, a - t), at(1, a + t), at(g.root, a + b), at(in, a + b)};
        dl->AddConvexPolyFilled(tooth, IM_ARRAYSIZE(tooth), col);
    }
}

// Customize's icon: two gears in mesh, a big one bottom left and a small one
// top right, in a square of half-size r. One tooth of the small gear points
// into a gap between two of the big one's.
void DrawGearsIcon(ImDrawList* dl, ImVec2 c, float r, ImU32 col) {
    const Gear big = {8, 0.75f, 0.33f, 0.64f, 0.42f}, little = {6, 0.70f, 0.30f, 0.62f, 0.40f};
    const float bigR = 0.69f * r, littleR = 0.47f * r;
    const float up = -3.14159265f / 4;  // the way from the big gear to the small one
    // Apart by the big gear's teeth, the small one's body, and a little air.
    const float off = (bigR + little.root * littleR + 0.10f * r) * cosf(up);
    const float half = (bigR + off + littleR) / 2;
    const ImVec2 b(c.x - half + bigR, c.y + half - bigR), l(b.x + off, b.y - off);
    DrawGear(dl, b, bigR, big, up + 3.14159265f / float(big.teeth), col);
    DrawGear(dl, l, littleR, little, up + 3.14159265f, col);
}

// One cell of the controller grid: the controller as a large drawing in its
// colour, which you drag onto a slot, with its name and then its battery under
// it. Its slot is in the top left corner. In the top right corner two gears open
// Customize, with a headset's icon beside them. A remembered controller that is
// off is dimmed, and says Off where the battery would be.
void DrawControllerCell(const Mac& m, const ControllerView* c, ImVec2 size) {
    const float u = U();
    const ImGuiStyle& st = ImGui::GetStyle();
    const bool live = c && c->haveInput;
    const PadState state = c ? FromGip(c->input, c->guide) : PadState{};
    const ImU32 color = ColorOf(m);
    ImGui::PushID(reinterpret_cast<const char*>(m.data()), reinterpret_cast<const char*>(m.data()) + m.size());
    ImGui::BeginChild("cell", size, ImGuiChildFlags_Borders,
                      ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoScrollWithMouse);
    ImDrawList* dl = ImGui::GetWindowDrawList();
    // The top right corner, from the right: the gears, then a headset in the jack.
    // The gears come before the drawing, so they get the click where they overlap.
    const ImVec2 wp = ImGui::GetWindowPos(), ws = ImGui::GetWindowSize(), start = ImGui::GetCursorPos();
    const float iconR = 9 * u;
    const ImVec2 gear(wp.x + ws.x - st.WindowPadding.x - 2 * u - iconR, wp.y + st.WindowPadding.y + iconR + 2 * u);
    const float gearW = ImGui::GetFrameHeight();
    ImGui::SetCursorScreenPos(ImVec2(std::floor(gear.x - gearW / 2), std::floor(gear.y - gearW / 2)));
    ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(0, 0, 0, 0));  // a plain icon until the mouse is on it
    ImGui::PushStyleVar(ImGuiStyleVar_FrameBorderSize, 0);
    if (ImGui::Button("###customize", ImVec2(gearW, gearW))) {
        g_ui.customize = m;
        g_ui.customizeOpen = true;
    }
    ImGui::PopStyleVar();
    ImGui::PopStyleColor();
    DrawGearsIcon(dl, gear, 11 * u, ImGui::IsItemHovered() ? TextCol() : MutedCol());
    if (ImGui::IsItemHovered()) ImGui::SetTooltip("Customize");
    if (c && c->headset) {
        const float r = iconR;
        const ImVec2 ctr(gear.x - gearW / 2 - 6 * u - r, gear.y);
        DrawHeadsetIcon(dl, ctr, r, c->headphonesPlaying ? LiveCol() : MutedCol());
        if (ImGui::IsMouseHoveringRect(ImVec2(ctr.x - r, ctr.y - r), ImVec2(ctr.x + r, ctr.y + r)))
            ImGui::SetTooltip(c->headphonesPlaying ? "Headset: playing" : "Headset plugged in, not playing");
    }
    // The top left corner: the slot it is assigned to, if any, level with the gears.
    const float lh = ImGui::GetTextLineHeight();
    const int slot = SlotOf(m);
    if (slot >= 0)
        dl->AddText(ImVec2(wp.x + start.x, std::floor(gear.y - lh / 2)), c ? TextCol() : MutedCol(),
                    ("Slot " + std::to_string(slot + 1)).c_str());
    ImGui::SetCursorPos(start);

    // The drawing and the two rows under it, the name and the battery, centred in the cell.
    const ImVec2 inner = ImGui::GetContentRegionAvail();
    const float rowH = lh * 2 + 3 * u;
    const float w =
        std::max(80 * u, std::min({inner.x, (inner.y - rowH - st.ItemSpacing.y) * kPadW / kPadH, 420 * u}));
    const float h = PadHeight(w);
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
    if (hovered) {
        ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
        dl->AddRectFilled(ImVec2(p0.x - 6 * u, p0.y - 6 * u), ImVec2(p0.x + w + 6 * u, p0.y + h + 6 * u),
                          T().light ? IM_COL32(0, 0, 0, 14) : IM_COL32(255, 255, 255, 10), 10 * u);
        if (ImGui::IsItemHovered(ImGuiHoveredFlags_DelayNormal) && !ImGui::IsMouseDown(ImGuiMouseButton_Left))
            ImGui::SetTooltip("Drag onto a slot to plug it in");
    }
    DrawPadAt(dl, p0, state, w, live, color);

    // Under it: the name (the nickname, or else the model), then the battery.
    const ImVec2 at = ImGui::GetCursorScreenPos();
    DrawTextCentered(dl, wp.x + start.x, inner.x, at.y, Title(m, c).c_str(), c ? TextCol() : MutedCol());
    const float y = at.y + lh + 3 * u;
    if (!c) DrawTextCentered(dl, wp.x + start.x, inner.x, y, "Off", MutedCol());
    // The row stays empty until the first battery report, or on its cable without batteries.
    const Battery battery = BatteryOf(c);
    if (battery.present) {
        const ImVec2 bs(28 * u, 14 * u);
        const ImVec2 b(wp.x + start.x + (inner.x - bs.x) / 2, y + (lh - bs.y) / 2);
        DrawBatteryIcon(dl, b, bs, battery);
        ImGui::SetCursorScreenPos(b);
        ImGui::Dummy(bs);
        if (ImGui::IsItemHovered())
            ImGui::SetTooltip(battery.level ? "%s" : "%s. It can turn itself off within minutes.", battery.text.c_str());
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
    DashedRect(dl, ImVec2(p.x + 1, p.y + 1), ImVec2(p.x + size.x - 1, p.y + size.y - 1),
               Col(Mix(T().panel, T().muted, 0.35f)), u, 6 * u);
    DrawTextCentered(dl, p.x, size.x, p.y + size.y / 2 - ImGui::GetTextLineHeight() / 2, "No controller", MutedCol());
}

// Pair's labels share one width, or it would shrink away from under the mouse.
float PairButtonWidth() { return ImGui::CalcTextSize("Pairing...").x + ImGui::GetStyle().FramePadding.x * 2; }

// The Pair button: it starts 60 s of pairing, as the adapter's own button does.
// While that runs it reads "Pairing...", or "Stop" under the mouse, and a click
// ends it. Returns true when it is clicked.
bool PairButton(bool pairing) {
    // "Stop" waits until the mouse has left since the last click, so that it
    // doesn't replace "Pair" the moment that is clicked.
    static bool hovered = false, left = true;
    if (!hovered) left = true;
    const bool clicked = ImGui::Button(!pairing ? "Pair###pair" : hovered && left ? "Stop###pair" : "Pairing...###pair",
                                       ImVec2(PairButtonWidth(), 0));
    hovered = ImGui::IsItemHovered();  // for the next frame
    if (clicked) left = false;
    if (hovered && !pairing)
        ImGui::SetTooltip("Lets a new controller pair for 60 seconds, as the adapter's own button does.");
    return clicked;
}

// The controllers in a 2 x 2 grid (more rows if more are remembered), in the
// same column as the slots, with Pair at the right above them.
void DrawControllers(const RadioView& rv, const std::vector<ControllerView>& cs, bool running) {
    const ImGuiStyle& st = ImGui::GetStyle();
    ImGui::SeparatorText("Controllers");
    const float width = ColumnWidth(), left = ColumnLeft(width);
    ImGui::SetCursorPosX(left);
    ImGui::AlignTextToFramePadding();
    if (!running)
        ImGui::TextDisabled("Start the driver to see controllers connect.");
    else if (cs.empty())
        ImGui::TextDisabled("No controllers connected. Turn one on, or press Pair to pair a new one.");
    else
        ImGui::TextDisabled("Drag a controller onto a slot. Its gears name it, set its colour and show its details.");

    char pairing[32] = "";
    if (running && rv.pairing) snprintf(pairing, sizeof pairing, "pairing, %d s left", rv.pairingSecondsLeft);
    const float pairW = PairButtonWidth() + (pairing[0] ? ImGui::CalcTextSize(pairing).x + st.ItemSpacing.x : 0);
    ImGui::SameLine();
    ImGui::SetCursorPosX(std::max(ImGui::GetCursorPosX(), left + width - pairW));
    if (pairing[0]) {
        ImGui::TextColored(Vec(T().info), "%s", pairing);
        ImGui::SameLine();
    }
    ImGui::BeginDisabled(g_driver.state() != DriverHost::State::kRunning);
    if (PairButton(rv.pairing)) {
        const bool on = !rv.pairing;
        g_driver.Post([on](Radio& r) { r.TogglePairing(on); });
    }
    ImGui::EndDisabled();

    // The ones in slots first, on or off, in slot order. Then the other connected
    // controllers, then the others we remember.
    std::vector<std::pair<Mac, const ControllerView*>> list;
    for (const auto& c : cs) list.push_back({c.addr, &c});
    for (const auto& kv : g_config.models) {
        bool connected = false;
        for (const auto& c : cs) connected = connected || c.addr == kv.first;
        if (!connected) list.push_back({kv.first, nullptr});
    }
    auto order = [](const Mac& m) {
        const int slot = SlotOf(m);
        return slot < 0 ? int(kSlots) : slot;
    };
    std::stable_sort(list.begin(), list.end(),
                     [&order](const auto& a, const auto& b) { return order(a.first) < order(b.first); });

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
        dl->AddRect(ImVec2(a.x - 3 * u, a.y - 3 * u), ImVec2(b.x + 3 * u, b.y + 3 * u), TextCol(), 5 * u, 0, 2 * u);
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
    const ImVec4 cur = Rgb(chosen ? current : T().padBody);
    float rgb[3] = {cur.x, cur.y, cur.z};
    if (ImGui::ColorEdit3("Other", rgb, ImGuiColorEditFlags_NoInputs))
        SetColor(m, true,
                 (uint32_t(rgb[0] * 255 + 0.5f) << 16) | (uint32_t(rgb[1] * 255 + 0.5f) << 8) |
                     uint32_t(rgb[2] * 255 + 0.5f));
    if (chosen && !preset) ring();
    ImGui::TextDisabled("Controllers don't report their colour, so pick it here.");
}

// Under the battery bar: what Oxide knows about this set of batteries, and a
// button to say that it is new. Oxide mostly sees that by itself (battery.h).
void DrawBatteryLearning(const Mac& m, const battery::Estimate& e) {
    if (!e.known) return;
    std::string say;
    if (e.checking)
        say = "Charged, or only rested? Oxide knows after half an hour of use.";
    else if (e.learned)
        say = "Learned from " + (e.sets == 1 ? std::string("one earlier set") : std::to_string(e.sets) + " earlier sets") +
              ". Used for " + Duration(ULONGLONG(e.secondsUsed * 1000)) +
              (e.fromStart ? " since full." : " since Oxide first saw them.");
    else if (e.fromStart)
        say = "Used for " + Duration(ULONGLONG(e.secondsUsed * 1000)) + " since full. Once they have run down, Oxide can "
              "tell how much is left.";
    else
        say = "Oxide is learning how long they last. It needs one set from full to empty.";
    ImGui::PushStyleColor(ImGuiCol_Text, ImGui::GetStyleColorVec4(ImGuiCol_TextDisabled));
    ImGui::TextWrapped("%s", say.c_str());
    ImGui::PopStyleColor();
    if (ImGui::Button("New or fully charged")) ImGui::OpenPopup("newbatteries");
    if (ImGui::IsItemHovered())
        ImGui::SetTooltip("Tells Oxide that these batteries are full now. It mostly notices by itself.");
    if (ImGui::BeginPopup("newbatteries")) {
        ImGui::TextUnformatted("Count from full now?");
        if (ImGui::Button("Yes, they are full")) {
            g_driver.Post([m](Radio& r) { r.NewBatteries(m); });
            ImGui::CloseCurrentPopup();
        }
        ImGui::SameLine();
        if (ImGui::Button("No")) ImGui::CloseCurrentPopup();
        ImGui::EndPopup();
    }
}

// The controller's headset jack: whether it gets sound, its volume and
// sidetone, and what the jack is doing.
void DrawHeadphoneSettings(const Mac& m, ControllerSettings& s, const ControllerView* c) {
    bool on = s.headphones;
    if (ImGui::Checkbox("Sound in its headset jack", &on)) {
        s.headphones = on;
        ApplySettings(m, s);
    }
    ImGui::SameLine();
    if (!g_config.headphones)
        ImGui::TextDisabled("(turn Headphones on at the top)");
    else if (!c)
        ImGui::TextDisabled("(controller off)");
    else if (c->headphonesPlaying)
        ImGui::TextColored(Vec(T().live), "playing");
    else if (c->headset)
        ImGui::TextDisabled("headset plugged in");
    else
        ImGui::TextDisabled("no headset found");
    int vol = s.headphoneVolume, side = s.sidetone;
    ImGui::SetNextItemWidth(-1);
    if (ImGui::SliderInt("##hpvol", &vol, 0, 100, "Volume %d")) {
        s.headphoneVolume = uint8_t(vol);
        ApplySettings(m, s);
    }
    if (ImGui::IsItemHovered())
        ImGui::SetTooltip("The headset's volume with Windows' volume at 100%%; Windows' volume keys turn it down from there");
    ImGui::SetNextItemWidth(-1);
    if (ImGui::SliderInt("##sidetone", &side, 0, 100, "Sidetone %d")) {
        s.sidetone = uint8_t(side);
        ApplySettings(m, s);
    }
    if (ImGui::IsItemHovered()) ImGui::SetTooltip("How much of your own mic you hear (headsets with a mic)");
}

// The idle power-off choice, as the General tab's list shows it.
std::string IdleOffText(unsigned minutes) {
    if (!minutes) return "Stays on when idle";
    if (minutes % 60 == 0)
        return "Turns off after " + std::to_string(minutes / 60) + (minutes == 60 ? " hour idle" : " hours idle");
    return "Turns off after " + std::to_string(minutes) + " minutes idle";
}

// Smart Rumble (gipdongle's smartrumble.h): on or off, how much it moves, and
// which triggers it may use.
void DrawSmartRumble(const Mac& m, ControllerSettings& s) {
    if (ImGui::Checkbox("Smart Rumble", &s.smartRumble)) ApplySettings(m, s);
    if (ImGui::IsItemHovered())
        ImGui::SetTooltip("Moves part of a game's rumble to the trigger that caused it: fire with RT, and RT buzzes.\n"
                          "Games that rumble the triggers themselves are left alone.");
    if (!s.smartRumble) return;
    for (int k = 0; k < 2; ++k) {
        ImGui::SameLine();
        if (ImGui::Checkbox(k ? "RT" : "LT", &s.smartTrigger[k])) ApplySettings(m, s);
        if (ImGui::IsItemHovered())
            ImGui::SetTooltip("Untick it if this trigger's motor doesn't work: its share then stays in the grips.");
    }
    int strength = s.smartStrength;
    ImGui::SetNextItemWidth(-1);
    if (ImGui::SliderInt("##smartstrength", &strength, 0, 100, "Smart Rumble strength %d")) {
        s.smartStrength = uint8_t(strength);
        ApplySettings(m, s);
    }
    if (ImGui::IsItemHovered()) ImGui::SetTooltip("How much of the rumble moves to the trigger");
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
    if (ImGui::Checkbox("Rumble", &rumble)) {
        s.rumble = rumble;
        ApplySettings(m, s);
    }
    ImGui::BeginDisabled(!s.rumble);
    DrawSmartRumble(m, s);
    ImGui::EndDisabled();
    bool rechargeable = s.rechargeable;
    if (ImGui::Checkbox("Rechargeable AAs (NiMH, such as eneloop)", &rechargeable)) {
        s.rechargeable = rechargeable;
        ApplySettings(m, s);
    }
    if (ImGui::IsItemHovered())
        ImGui::SetTooltip("Rechargeable AAs have a lower voltage, so a controller reports them as medium even when\n"
                          "fully charged. Ticked, medium counts as full. Oxide also notices by itself, once two\n"
                          "sets in a row have started at medium.");
    bool follow = s.ledFollowsBattery;
    if (ImGui::Checkbox("Xbox button light shows the battery", &follow)) {
        s.ledFollowsBattery = follow;
        ApplySettings(m, s);
    }
    if (ImGui::IsItemHovered()) ImGui::SetTooltip("Bright when full, dimmer as it runs down. Untick to set it yourself.");
    // Following the battery, the slider shows what the light is now and can't be moved.
    int led = LedBrightness(s, c ? c->status : -1, c && c->battery.rechargeable);
    ImGui::BeginDisabled(s.ledFollowsBattery);
    ImGui::SetNextItemWidth(-1);
    if (ImGui::SliderInt("##led", &led, 0, 50, "Xbox button light %d")) {
        s.ledBrightness = uint8_t(led);
        ApplySettings(m, s);
    }
    ImGui::EndDisabled();
    static const uint8_t kIdleChoices[] = {5, 10, 15, 30, 60, 0};
    ImGui::SetNextItemWidth(-1);
    if (ImGui::BeginCombo("##idleoff", IdleOffText(s.idleOffMinutes).c_str())) {
        for (uint8_t v : kIdleChoices) {
            if (ImGui::Selectable(IdleOffText(v).c_str(), v == s.idleOffMinutes)) {
                s.idleOffMinutes = v;
                ApplySettings(m, s);
            }
            if (v == s.idleOffMinutes) ImGui::SetItemDefaultFocus();
        }
        ImGui::EndCombo();
    }
    if (ImGui::IsItemHovered())
        ImGui::SetTooltip("Idle means no buttons pressed and no stick or trigger moved. A drifting stick doesn't count.");
    ImGui::SeparatorText("Headphones");
    DrawHeadphoneSettings(m, s, c);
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

// The background of the deadzone plots: darker than the dialog on dark themes,
// a light grey on light ones.
uint32_t PlotWell() { return T().light ? Mix(T().card, T().text, 0.06f) : Mix(T().bg, 0x000000, 0.35f); }

// A stick's travel seen from above: the deadzone (red), the outer deadzone
// (amber ring), where the stick is (grey dot) and what games get (a dot in the
// theme's "live" colour).
void DrawStickPlot(int16_t x, int16_t y, int inner, int outer, float size, bool live) {
    const float u = U();
    const ImVec2 p = ImGui::GetCursorScreenPos();
    ImGui::Dummy(ImVec2(size, size));
    ImDrawList* dl = ImGui::GetWindowDrawList();
    const ImVec2 c(p.x + size / 2, p.y + size / 2);
    const float r = size / 2 - 8 * u;
    const uint32_t well = PlotWell();
    const ImU32 grid = Col(Mix(well, T().text, 0.10f));
    dl->AddRectFilled(p, ImVec2(p.x + size, p.y + size), Col(well), 8 * u);
    dl->AddLine(ImVec2(c.x - r, c.y), ImVec2(c.x + r, c.y), grid, u);
    dl->AddLine(ImVec2(c.x, c.y - r), ImVec2(c.x, c.y + r), grid, u);
    dl->AddCircle(c, r, Col(Mix(well, T().text, 0.30f)), 64, 1.5f * u);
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
    dl->AddCircleFilled(at(x, y), 5 * u, Col(Mix(well, T().text, 0.55f)), 16);
    dl->AddCircleFilled(at(ox, oy), 4 * u, LiveCol(), 16);
}

// A trigger's travel left to right: the deadzone (red) and outer deadzone
// (amber), how far it is pulled (grey, top) and what games get (the theme's
// "live" colour, below).
void DrawTriggerBar(uint16_t v, int inner, int outer, float w, bool live) {
    const float u = U(), h = 22 * u;
    const ImVec2 p = ImGui::GetCursorScreenPos();
    ImGui::Dummy(ImVec2(w, h));
    ImDrawList* dl = ImGui::GetWindowDrawList();
    const uint32_t well = PlotWell();
    dl->AddRectFilled(p, ImVec2(p.x + w, p.y + h), Col(well), 4 * u);
    if (inner) dl->AddRectFilled(p, ImVec2(p.x + w * float(inner) / 100, p.y + h), IM_COL32(226, 80, 64, 70), 4 * u);
    if (outer)
        dl->AddRectFilled(ImVec2(p.x + w * (1 - float(outer) / 100), p.y), ImVec2(p.x + w, p.y + h),
                          IM_COL32(220, 170, 60, 70), 4 * u);
    if (live) {
        const float raw = float(v) / 1023, out = float(ApplyTriggerDeadzone(v, inner, outer)) / 1023;
        if (raw > 0)
            dl->AddRectFilled(ImVec2(p.x + 2 * u, p.y + 3 * u), ImVec2(p.x + 2 * u + (w - 4 * u) * raw, p.y + h / 2 - u),
                              Col(Mix(well, T().text, 0.55f)), 2 * u);
        if (out > 0)
            dl->AddRectFilled(ImVec2(p.x + 2 * u, p.y + h / 2 + u), ImVec2(p.x + 2 * u + (w - 4 * u) * out, p.y + h - 3 * u),
                              LiveCol(), 2 * u);
    }
    dl->AddRect(p, ImVec2(p.x + w, p.y + h), Col(T().border), 4 * u, 0, u);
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
    ImGui::TextDisabled("Grey: the controller as it is. Coloured: what games get.");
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

// The Desktop tab: what the controller does while no game is using it.
void DrawDesktop(const Mac& m) {
    ControllerSettings s = g_config.settings[m];
    bool on = s.desktop;
    if (ImGui::Checkbox("Work the desktop when no game is using it", &on)) {
        s.desktop = on;
        ApplySettings(m, s);
    }
    ImGui::BeginDisabled(!s.desktop);
    int speed = s.pointerSpeed;
    ImGui::SetNextItemWidth(-1);
    if (ImGui::SliderInt("##pointer", &speed, 1, 100, "Pointer speed %d")) {
        s.pointerSpeed = uint8_t(speed);
        ApplySettings(m, s);
    }
    if (ImGui::IsItemHovered()) ImGui::SetTooltip("How fast the pointer goes with the stick pushed all the way");
    if (ImGui::BeginTable("desktopcontrols", 2, ImGuiTableFlags_SizingFixedFit)) {
        static const char* kControls[][2] = {
            {"Right stick", "moves the pointer, slowly near the middle"},
            {"Left stick", "up and down scrolls"},
            {"RT or A", "left click (hold to drag)"},
            {"LT or X", "right click"},
        };
        for (const auto& row : kControls) {
            ImGui::TableNextColumn();
            ImGui::TextUnformatted(row[0]);
            ImGui::TableNextColumn();
            ImGui::TextDisabled("%s", row[1]);
        }
        ImGui::EndTable();
    }
    ImGui::EndDisabled();
    ImGui::Spacing();
    ImGui::TextWrapped("A game counts as using it while it's the program in front and has a controller open.");
}

// 1129028 as "1,129,028".
std::string Grouped(uint64_t n) {
    std::string s = std::to_string(n);
    for (int i = int(s.size()) - 3; i > 0; i -= 3) s.insert(size_t(i), ",");
    return s;
}

// What a controller's lifetime counter counts (tools/gipdongle/README.md,
// "Telemetry"). Microsoft doesn't say, so these are from pressing everything in
// turn and watching which one went up. A question mark is a guess that has not
// been checked.
const char* CounterName(uint16_t tag) {
    static const char* kButtons[16] = {"A", "B", "X", "Y", "D-pad up", "D-pad right", "D-pad down", "D-pad left",
                                       "Xbox button", "View", "Menu", "Pair button", "L3", "R3", "LB", "RB"};
    static const char* kTriggers[4] = {"LT released", "LT pulled", "RT released", "RT pulled"};
    static const char* kSticks[10] = {"L stick centre", "L stick right", "L stick left", "L stick up", "L stick down",
                                      "R stick centre", "R stick right", "R stick left", "R stick up", "R stick down"};
    static const char* kMotors[8] = {"L motor runs", "R motor runs", "LT motor runs", "RT motor runs",
                                     "L motor time", "R motor time", "LT motor time", "RT motor time"};
    if (tag == 0x01) return "Minutes on";
    if (tag == 0x05) return "Times saved?";
    if (tag == 0x11) return "USB cable?";
    if (tag == 0x38) return "Share button?";
    if (tag >= 0x20 && tag <= 0x2F) return kButtons[tag - 0x20];
    if (tag >= 0x40 && tag <= 0x43) return kTriggers[tag - 0x40];
    if (tag >= 0x50 && tag <= 0x59) return kSticks[tag - 0x50];
    if (tag >= 0x60 && tag <= 0x67) return kMotors[tag - 0x60];
    // From here on, only Series X|S controllers have them.
    switch (tag) {
        case 0x72: return "L stick far right?";
        case 0x74: return "L stick far left?";
        case 0x76: return "L stick far up?";
        case 0x78: return "L stick far down?";
        case 0x7C: return "R stick far right?";
        case 0x7E: return "R stick far left?";
        case 0x80: return "R stick far up?";
        case 0x82: return "R stick far down?";
        case 0xC1: return "Last connect, ms?";
        case 0xC2: return "Last pairing, ms?";
        case 0xC3: return "Times connected";
        case 0xC4: return "Times paired";
    }
    return "?";
}

// Series X|S controllers also give measurements among the counters: two 16-bit
// numbers in one value, which go down as well as up.
bool IsMeasurement(uint16_t tag) { return (tag >= 0x9A && tag <= 0xB3) || (tag >= 0xD6 && tag <= 0xE1); }

// Every press of every button in its life, triggers and stick directions aside.
uint64_t ButtonPresses(const telemetry::Records& r) {
    uint64_t n = 0;
    for (const auto& x : r)
        if (x.first >= 0x20 && x.first <= 0x2F) n += x.second;
    return n;
}

// The counters of one controller as they were when its Stats tab was first
// opened or last started over, so that the tab can say what has changed. Kept
// while Oxide runs: the tests on the General tab change some of them.
struct StatsSeen {
    telemetry::Records base, last;
    std::map<uint16_t, double> changedAt;  // by ImGui::GetTime
    ULONGLONG since = 0, asked = 0;
};
std::map<Mac, StatsSeen> g_stats;

// The Stats tab's measurements, for controllers that have them: where the
// triggers are at rest and pulled, as set in the factory and now, and how far the
// sticks usually go (tools/gipdongle/README.md, "Telemetry").
void DrawMeasurements(const telemetry::Records& all) {
    auto find = [&all](uint16_t tag) -> const uint32_t* {
        for (const auto& x : all)
            if (x.first == tag) return &x.second;
        return nullptr;
    };
    const uint32_t *restMade = find(0xD6), *pullMade = find(0xD9), *rest = find(0xDA), *pull = find(0xDD);
    const uint32_t *lx = find(0x9E), *ly = find(0x9F), *rx = find(0xA2), *ry = find(0xA3);
    const bool triggers = restMade && pullMade && rest && pull, sticks = lx && ly && rx && ry;
    if (!triggers && !sticks) return;
    auto high = [](uint32_t v) { return int(v >> 16); };
    auto low = [](uint32_t v) { return int(v & 0xFFFF); };
    auto cell = [](const std::string& s, bool faint = false) {
        ImGui::TableNextColumn();
        if (faint) ImGui::TextDisabled("%s", s.c_str());
        else ImGui::TextUnformatted(s.c_str());
    };
    ImGui::SeparatorText("Sticks and triggers");
    const ImGuiTableFlags flags = ImGuiTableFlags_SizingStretchSame | ImGuiTableFlags_NoSavedSettings;
    ImGui::BeginGroup();  // so that the tooltip belongs to the whole table
    if (triggers && ImGui::BeginTable("triggers", 5, flags)) {
        for (const char* h : {"", "Rest, factory", "Rest, now", "Pulled, factory", "Pulled, now"}) cell(h, true);
        auto percent = [](int v) {
            char b[16];
            snprintf(b, sizeof b, "%.1f%%", v * 100 / 65535.0);
            return std::string(b);
        };
        auto row = [&](const char* name, auto half) {
            cell(name);
            for (const uint32_t* v : {restMade, rest, pullMade, pull}) cell(percent(half(*v)));
        };
        row("LT", high);
        row("RT", low);
        ImGui::EndTable();
    }
    ImGui::EndGroup();
    if (triggers && ImGui::IsItemHovered())
        ImGui::SetTooltip("What the trigger's sensor reads, as a part of its whole range. If \"now\" moves far\n"
                          "from \"factory\" over time, the trigger may be wearing.");
    ImGui::BeginGroup();
    if (sticks && ImGui::BeginTable("sticks", 5, flags)) {
        for (const char* h : {"Usual push", "Right", "Left", "Up", "Down"}) cell(h, true);
        // 32768 is the middle; a pair that was never measured is 0.
        auto row = [&](const char* name, uint32_t x, uint32_t y) {
            cell(name);
            auto push = [&](uint32_t pair, int away) {
                cell(pair ? std::to_string(std::max(0, away) * 100 / 32768) + "%" : "-");
            };
            push(x, high(x) - 32768);
            push(x, 32768 - low(x));
            push(y, high(y) - 32768);
            push(y, 32768 - low(y));
        };
        row("L stick", *lx, *ly);
        row("R stick", *rx, *ry);
        ImGui::EndTable();
    }
    ImGui::EndGroup();
    if (sticks && ImGui::IsItemHovered())
        ImGui::SetTooltip("About how far the stick has usually been pushed each way, as the controller\n"
                          "seems to measure it. 100%% is as far as its numbers go.");
    ImGui::Spacing();
}

// The Stats tab: every lifetime counter the controller has, live.
void DrawStats(const Mac& m, const ControllerView* c) {
    const float u = U();
    StatsSeen& seen = g_stats[m];
    const ULONGLONG now = GetTickCount64();
    if (c && !c->telemetryOff && now - seen.asked >= 1000) {  // the driver keeps it fresh for 3 s
        seen.asked = now;
        g_driver.Post([m](Radio& r) { r.WatchTelemetry(m); });
    }
    if (!c || c->telemetry.empty()) {
        ImGui::TextDisabled("%s", !c                ? "Turn the controller on to see its counters."
                                  : c->telemetryOff ? "This controller doesn't give any counters."
                                                    : "Waiting for the controller's counters...");
        return;
    }
    telemetry::Records all = c->telemetry;
    std::sort(all.begin(), all.end());
    auto find = [](const telemetry::Records& r, uint16_t tag) -> const uint32_t* {
        for (const auto& x : r)
            if (x.first == tag) return &x.second;
        return nullptr;
    };
    if (seen.base.empty()) {
        seen.base = all;
        seen.since = now;
        seen.changedAt.clear();
    }
    for (const auto& x : all) {
        const uint32_t* was = find(seen.last, x.first);
        if (was && *was != x.second) seen.changedAt[x.first] = ImGui::GetTime();
    }
    seen.last = all;

    if (const uint32_t* minutes = find(all, 0x01))
        ImGui::Text("On for %s hours (%s days) in its life, with %s button presses", Grouped(*minutes / 60).c_str(),
                    Grouped(*minutes / 1440).c_str(), Grouped(ButtonPresses(all)).c_str());
    ImGui::TextDisabled("+ is the change in the last %s.", Duration(now - seen.since).c_str());
    ImGui::SameLine();
    if (ImGui::SmallButton("Start over")) seen.base.clear();
    if (ImGui::IsItemHovered()) ImGui::SetTooltip("Counts the changes from now on. The controller's own totals stay as they are.");
    ImGui::SameLine();
    ImGui::TextDisabled("(?)");
    if (ImGui::IsItemHovered())
        ImGui::SetTooltip("The controller keeps these itself, for life. Microsoft doesn't say what they count, so the names\n"
                          "come from watching them. A question mark means that it's a guess, or not known at all.");

    DrawMeasurements(all);
    all.erase(std::remove_if(all.begin(), all.end(), [](const auto& x) { return IsMeasurement(x.first); }), all.end());

    // Two columns of counters, so that all of them are in view.
    const int half = (int(all.size()) + 1) / 2;
    const float rowH = ImGui::GetTextLineHeight() + 3 * u;
    const ImGuiViewport* vp = ImGui::GetMainViewport();
    const float room = vp->WorkPos.y + vp->WorkSize.y - ImGui::GetCursorScreenPos().y - 64 * u;
    const bool scroll = half * rowH > room;
    ImGui::PushStyleVar(ImGuiStyleVar_CellPadding, ImVec2(4 * u, 1.5f * u));
    if (ImGui::BeginTable("stats", 9, (scroll ? ImGuiTableFlags_ScrollY : 0) | ImGuiTableFlags_NoSavedSettings,
                          ImVec2(0, scroll ? std::max(room, 160 * u) : 0))) {
        const float tagW = ImGui::CalcTextSize("00").x, totalW = ImGui::CalcTextSize("88,888,888").x,
                    upW = ImGui::CalcTextSize("+88888").x;
        for (int side = 0; side < 2; ++side) {
            if (side) ImGui::TableSetupColumn("gap", ImGuiTableColumnFlags_WidthFixed, 4 * u);
            ImGui::TableSetupColumn("tag", ImGuiTableColumnFlags_WidthFixed, tagW);
            ImGui::TableSetupColumn("name", ImGuiTableColumnFlags_WidthStretch);
            ImGui::TableSetupColumn("total", ImGuiTableColumnFlags_WidthFixed, totalW);
            ImGui::TableSetupColumn("up", ImGuiTableColumnFlags_WidthFixed, upW);
        }
        auto right = [](const std::string& s) {
            ImGui::SetCursorPosX(ImGui::GetCursorPosX() + std::max(0.0f, ImGui::GetContentRegionAvail().x - ImGui::CalcTextSize(s.c_str()).x));
            ImGui::TextUnformatted(s.c_str());
        };
        for (int row = 0; row < half; ++row) {
            ImGui::TableNextRow();
            for (int side = 0; side < 2; ++side) {
                const size_t i = size_t(row + side * half);
                if (i >= all.size()) break;
                const auto& x = all[i];
                const int col = side * 5;
                // lit for 2 s after it changed, fading
                const auto at = seen.changedAt.find(x.first);
                const float lit = at == seen.changedAt.end() ? 0 : float(std::clamp(1 - (ImGui::GetTime() - at->second) / 2, 0.0, 1.0));
                if (lit > 0) {
                    ImVec4 glow = Vec(T().live);
                    glow.w = 0.45f * lit;
                    for (int k = 0; k < 4; ++k) ImGui::TableSetBgColor(ImGuiTableBgTarget_CellBg, ImGui::GetColorU32(glow), col + k);
                }
                const ImVec4 text = ImGui::GetStyleColorVec4(ImGuiCol_Text), faint = ImGui::GetStyleColorVec4(ImGuiCol_TextDisabled);
                const bool bright = lit > 0.25f;  // faint text would be lost on the glow
                ImGui::TableSetColumnIndex(col);
                ImGui::TextColored(bright ? text : faint, "%02X", unsigned(x.first));
                ImGui::TableSetColumnIndex(col + 1);
                const char* name = CounterName(x.first);
                ImGui::TextColored(bright || !strchr(name, '?') ? text : faint, "%s", name);
                if ((x.first == 0x50 || x.first == 0x55) && ImGui::IsItemHovered())
                    ImGui::SetTooltip("Each time the stick comes back to the middle, even after a tiny nudge. A stick that\n"
                                      "rests a little off the middle can count a lot of these by trembling.");
                ImGui::TableSetColumnIndex(col + 2);
                right(Grouped(x.second));
                const uint32_t* was = find(seen.base, x.first);
                if (was && *was != x.second) {
                    ImGui::TableSetColumnIndex(col + 3);
                    ImGui::PushStyleColor(ImGuiCol_Text, bright ? text : Vec(T().live));
                    right(x.second > *was ? "+" + std::to_string(x.second - *was) : "-" + std::to_string(*was - x.second));
                    ImGui::PopStyleColor();
                }
            }
        }
        ImGui::EndTable();
    }
    ImGui::PopStyleVar();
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
        const Battery battery = BatteryOf(c);
        if (battery.present) {
            ImGui::BeginGroup();
            ImGui::TextUnformatted(battery.text.c_str());
            ImGui::PushStyleColor(ImGuiCol_PlotHistogram, Vec(BatteryRgb(battery)));
            ImGui::ProgressBar(battery.fill, ImVec2(-1, 8 * u), "");
            ImGui::PopStyleColor();
            ImGui::EndGroup();
            if (ImGui::IsItemHovered())
                ImGui::SetTooltip("Controllers only report four levels: full, medium (about half), low (about a\n"
                                  "quarter) and critical. At critical it can turn itself off within minutes.\n"
                                  "Oxide times how long each one lasts, and works out the rest from that.");
            DrawBatteryLearning(m, c->battery);
        } else if (battery.known) {
            ImGui::TextDisabled("No batteries: powered by its cable");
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
            if (ImGui::BeginTabItem("Desktop")) {
                DrawDesktop(m);
                ImGui::EndTabItem();
            }
            if (ImGui::BeginTabItem("Stats")) {
                DrawStats(m, c);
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

// The theme menu, over its button (`corner` is the button's top right, as the
// button sits at the window's bottom): the themes by maker, each with a strip of its colours (background, card, button,
// accent, controller body, face buttons). Pointing at one shows it meanwhile;
// clicking keeps it.
void DrawThemeMenu(ImVec2 corner) {
    int pointed = -1;
    ImGui::SetNextWindowPos(ImVec2(corner.x, corner.y - 4 * U()), ImGuiCond_Appearing, ImVec2(1, 1));
    if (ImGui::BeginPopup("themes")) {
        const float u = U(), lh = ImGui::GetTextLineHeight(), chip = lh * 0.8f, gap = 2 * u;
        const char* maker = nullptr;
        for (int i = 0; i < kThemeCount; ++i) {
            const Theme& t = kThemes[i];
            if (!maker || strcmp(maker, t.maker) != 0) {
                maker = t.maker;
                ImGui::SeparatorText(maker);
            }
            ImGui::PushID(i);
            const ImVec2 p = ImGui::GetCursorScreenPos();
            if (ImGui::Selectable("##theme", i == g_theme, 0, ImVec2(300 * u, lh + 4 * u))) {
                g_theme = i;
                SaveConfig();
            }
            if (ImGui::IsItemHovered()) pointed = i;
            ImDrawList* dl = ImGui::GetWindowDrawList();
            const uint32_t strip[] = {t.bg,      t.card,      t.button,    t.accent,   t.padBody,
                                      t.face[0], t.face[1],   t.face[2],   t.face[3]};
            const float y = p.y + 2 * u + (lh - chip) / 2;
            float x = p.x + 4 * u;
            for (uint32_t rgb : strip) {
                dl->AddRectFilled(ImVec2(x, y), ImVec2(x + chip, y + chip), Col(rgb), 2 * u);
                dl->AddRect(ImVec2(x, y), ImVec2(x + chip, y + chip), Col(T().text, 0.25f), 2 * u);
                x += chip + gap;
            }
            dl->AddText(ImVec2(x + 8 * u, p.y + 2 * u), TextCol(), t.name);
            ImGui::PopID();
        }
        ImGui::EndPopup();
    }
    g_themePreview = pointed;
}

// Lists the output devices and what "Automatic" would pick from them.
void ListOutputs() {
    g_ui.outputs = loopback::ListOutputDevices();
    g_ui.automatic = loopback::AutomaticOutput(g_ui.outputs, &g_ui.automaticWhy);
    g_ui.outputsListed = true;
}

std::string AutomaticLabel() {
    return g_ui.automatic.id.empty() ? "Automatic: none found" : "Automatic: " + g_ui.automatic.name;
}

// The name of the controllers' output device, for its button.
std::string OutputLabel() {
    if (g_config.headphonesDevice.empty()) return AutomaticLabel();
    for (const auto& o : g_ui.outputs)
        if (o.id == g_config.headphonesDevice) return o.name;
    return "the picked device (not available)";
}

// Headphones are on and Automatic finds no device that plays nowhere, so the
// headsets get a copy of Windows' output.
bool NoDummyDevice() {
    return g_config.headphones && g_config.headphonesDevice.empty() && g_ui.outputsListed && g_ui.automatic.id.empty();
}

// Sends the headphones settings to the driver.
void PostHeadphones() {
    bool on = g_config.headphones, copy = g_config.headphonesCopy;
    std::wstring dev = g_config.headphonesDevice;
    g_driver.Post([on, dev, copy](Radio& r) { r.SetHeadphones(on, dev, copy); });
}

const char* const kHeadphonesLabel = "Headphones: Send audio to headphone jack";
const char* const kCopyLabel = "Copy: Speakers keep playing";

// Headphones: what Windows plays goes to every controller's headset jack.
// Normally through the controllers' own output device, one that plays
// nowhere, which Windows switches to while a headset plays; with "Copy", the
// driver plays the same sound on the speakers. The jack needs the security
// handshake, which starts for each controller when this is on.
// Two rows of the top bar, their controls starting at `labelW` as the rows
// above do: the two checkboxes; then the device, in the warning colour if none
// fits. What is playing is in the log window.
void DrawAudioRows(float labelW) {
    if (!g_ui.outputsListed) ListOutputs();  // once, for the label
    const ImGuiStyle& st = ImGui::GetStyle();
    ImGui::AlignTextToFramePadding();
    ImGui::TextDisabled("Audio");
    ImGui::SameLine(labelW);
    if (ImGui::Checkbox(kHeadphonesLabel, &g_config.headphones)) {
        SaveConfig();
        PostHeadphones();
    }
    if (ImGui::IsItemHovered())
        ImGui::SetTooltip("What Windows plays goes to every controller with headphones in its jack.\n"
                          "While one plays, Windows' output is the device picked here, and goes back after.\n"
                          "Windows' volume keys set the headsets' volume; each controller's own is under its gears.");
    ImGui::SameLine(0, st.ItemSpacing.x * 2);
    if (ImGui::Checkbox(kCopyLabel, &g_config.headphonesCopy)) {
        SaveConfig();
        if (g_config.headphones) PostHeadphones();
    }
    if (ImGui::IsItemHovered())
        ImGui::SetTooltip("On: the speakers play along with the headsets. Windows' volume keys move both.\n"
                          "Off: only the headsets play. The headsets never notice the change.");
    const float ticksEnd = ImGui::GetItemRectMax().x;

    ImGui::SetCursorPosX(labelW);
    ImGui::AlignTextToFramePadding();
    ImGui::TextDisabled("Using dummy device:");
    ImGui::SameLine();
    ImGui::SetNextItemWidth(std::max(120 * U(), ticksEnd - ImGui::GetCursorScreenPos().x));  // ends level with Copy
    ImGui::PushStyleColor(ImGuiCol_Text, Vec(NoDummyDevice() ? T().warn : T().text));
    const bool open = ImGui::BeginCombo("##hpdevice", OutputLabel().c_str());
    ImGui::PopStyleColor();
    if (open) {
        if (ImGui::IsWindowAppearing()) ListOutputs();
        if (ImGui::Selectable(AutomaticLabel().c_str(), g_config.headphonesDevice.empty()) &&
            !g_config.headphonesDevice.empty()) {
            g_config.headphonesDevice.clear();
            SaveConfig();
            if (g_config.headphones) PostHeadphones();
        }
        if (ImGui::IsItemHovered()) {
            const std::string tip = (g_ui.automatic.id.empty() ? "Nothing found that plays nowhere: "
                                                               : "It plays nowhere: ") +
                                    g_ui.automaticWhy + ".";
            ImGui::SetTooltip("%s", tip.c_str());
        }
        ImGui::Separator();
        for (const auto& o : g_ui.outputs) {
            ImGui::PushID(o.name.c_str());
            std::string label = o.isDefault ? o.name + "  (Windows' output now)" : o.name;
            if (ImGui::Selectable(label.c_str(), o.id == g_config.headphonesDevice) &&
                o.id != g_config.headphonesDevice) {
                g_config.headphonesDevice = o.id;
                SaveConfig();
                if (g_config.headphones) PostHeadphones();
            }
            ImGui::PopID();
        }
        ImGui::EndCombo();
    }
    if (ImGui::IsItemHovered())
        ImGui::SetTooltip("The controllers' own output, one that plays nowhere. Windows switches to it while a\n"
                          "headset plays, so the speakers play only with Copy on. Automatic picks the quickest one:\n"
                          "Steam's virtual output if nothing listens to it, else Voicemeeter VAIO3 Input.");
}

// The app's logo as a texture `height` pixels tall, and its width (defined with
// the Direct3D code below). 0 if there is none.
ImTextureID LogoTexture(int height, int* width);

// The font for the name beside the logo: Segoe UI Semibold when Windows has it
// (CreateUiContext loads it second), otherwise the window's own font.
ImFont* MarkFont() {
    const ImVector<ImFont*>& fonts = ImGui::GetIO().Fonts->Fonts;
    return fonts.Size > 1 ? fonts[1] : ImGui::GetFont();
}

// Draws the logo, with the name centred under it, at the window's right edge.
// Together they fill the height from the top bar's first row to just above the
// line under its three rows; the picture takes what the name leaves. They keep
// that size when warnings make the bar taller. Returns the width they take.
// Call it with the cursor at the first row.
float DrawBrand() {
    const ImGuiStyle& style = ImGui::GetStyle();
    const float top = std::floor(ImGui::GetCursorScreenPos().y);
    const float right = ImGui::GetWindowPos().x + ImGui::GetWindowWidth() - style.WindowPadding.x;
    ImFont* font = MarkFont();
    const float size = std::floor(ImGui::GetFontSize() * 1.45f);
    const ImVec2 text = font->CalcTextSizeA(size, FLT_MAX, 0, "Oxide");
    // The line runs through the middle of the "Virtual slots" text, a spacing
    // below the rows. The gap above it is about the window's own padding.
    const float height = ImGui::GetFrameHeight() * 3 + style.ItemSpacing.y * 3 + ImGui::GetFontSize() / 2 - 6 * U();
    const float nameH = std::floor(size * 0.8f);  // down to the letters' feet
    // The picture's last rows hold only its shadow, so the name tucks up into them.
    const float logoH = std::floor(height - nameH + size * 0.15f);
    int logoW = 0;
    const ImTextureID logo = LogoTexture(int(logoH), &logoW);
    const float w = std::max(float(logoW), text.x), left = std::floor(right - w);
    ImDrawList* dl = ImGui::GetWindowDrawList();
    float textY = top;
    if (logo) {
        const float x = std::floor(left + (w - float(logoW)) / 2);
        dl->AddImage(logo, ImVec2(x, top), ImVec2(x + float(logoW), top + logoH));  // pixel for pixel
        textY = std::floor(top + height - nameH);
    }
    dl->AddText(font, size, ImVec2(std::floor(left + (w - text.x) / 2), textY), ImGui::GetColorU32(ImGuiCol_Text), "Oxide");
    return w;
}

void StartDriver() {
    DriverHost::Options o;
    o.slots = g_config.slots;
    o.settings = g_config.settings;
    o.headphones = g_config.headphones;
    o.headphonesDevice = g_config.headphonesDevice;
    o.headphonesCopy = g_config.headphonesCopy;
    g_driver.Start(o);
}

// ---------------------------------------------------------------------------
// Taking the adapter over while Oxide runs
//
// The helper service (tools/gipsvc) puts the adapter back on Microsoft's driver
// when Oxide ends, however it ends: closed, ended in Task Manager, crashed, or
// closed by a shutdown. It holds a handle to Oxide's process for that, so
// nothing in Oxide has to run. Once it has said it will ("guard"), Oxide moves
// the adapter to WinUSB and starts our driver by itself: when it starts, and
// again whenever the adapter is plugged in, or Start is pressed. Without the
// service it leaves the adapter's driver alone: Start then works only if the
// adapter is already on WinUSB (gipbind winusb).
// ---------------------------------------------------------------------------

enum class GuardState { kAsking, kHeld, kRefused };
std::atomic<GuardState> g_guard{GuardState::kAsking};
std::string g_guardWhy;  // why not, written before kRefused is stored

void AskForGuard() {
    std::thread([] {
        std::string response;
        DWORD err = 0;
        const bool answered = helper::Request("guard", &response, &err);
        if (answered && response.rfind("ok\n", 0) == 0) {
            printf("Helper service: %s", response.c_str() + 3);
            g_guard = GuardState::kHeld;
            return;
        }
        if (!answered)
            g_guardWhy = "the helper service is not running (" + gip::ErrorText(err) + ")";
        else if (response.rfind("error unknown request", 0) == 0)
            g_guardWhy = "the helper service is out of date";
        else
            g_guardWhy = "the helper service said: " + response.substr(response.rfind("error ", 0) == 0 ? 6 : 0);
        while (!g_guardWhy.empty() && g_guardWhy.back() == '\n') g_guardWhy.pop_back();
        printf("Not taking the adapter over: %s. Install the service from an elevated terminal: gipsvc install\n",
               g_guardWhy.c_str());
        g_guard = GuardState::kRefused;
    }).detach();
}

struct TakeOver {
    bool off = false;        // the user stopped it, or the switch failed; until Start
    bool tried = false;      // the adapter, since it was plugged in, has had its try
    bool switching = false;  // gipbind winusb is running for it
};
TakeOver g_takeOver;

// Called every time round the main loop, in the tray too.
void TakeOverStep() {
    TakeOver& t = g_takeOver;
    if (g_guard != GuardState::kHeld || t.off || g_toolBusy) return;
    const AdapterStatus a = g_adapter.Get();  // after the busy check: gipbind's last look is in
    if (!a.known) return;
    if (!a.present) {
        t.tried = t.switching = false;
        return;
    }
    const bool stopped = g_driver.state() == DriverHost::State::kStopped;
    if (t.switching) {  // gipbind winusb has finished
        t.switching = false;
        if (a.onWinUsb && stopped) {
            StartDriver();
        } else if (!a.onWinUsb) {
            printf("Oxide could not take the adapter over (see above). Start tries again.\n");
            t.off = true;
        }
        return;
    }
    if (t.tried || !stopped) return;
    t.tried = true;
    if (a.onWinUsb) {
        StartDriver();
    } else {
        printf("Taking the adapter over from Microsoft's driver; it goes back when Oxide closes.\n");
        t.switching = true;
        GipbindAsync(L"winusb");
    }
}

// The top bar. From the left: our driver's row, and under it
// what is wrong while it is stopped, if anything; then the headphones' two
// rows; at the right, the logo. The radio's figures are in the log window.
void DrawTopBar(const RadioView& rv, bool running) {
    const AdapterStatus a = g_adapter.Get();
    const DriverHost::State st = g_driver.state();
    // Until the helper service answers, it may still be putting the adapter
    // back after the last Oxide, so Start waits; and while gipbind moves the
    // adapter over.
    const bool busy = g_toolBusy.load() || g_guard == GuardState::kAsking;
    const bool stopped = st == DriverHost::State::kStopped;
    const ImVec4 warn = Vec(T().warn);
    const ImGuiStyle& style = ImGui::GetStyle();
    const ImVec2 start = ImGui::GetCursorPos();
    const std::string err = g_driver.error();
    // What is wrong while stopped, a row each. They push the audio down.
    const bool unplugged = a.known && !a.present, refused = g_guard == GuardState::kRefused;
    const int audioRow = 1 + (stopped && (unplugged || !err.empty()) ? 1 : 0) + (stopped && refused ? 1 : 0);
    const float rowH = ImGui::GetFrameHeight() + style.ItemSpacing.y;
    const float barH = rowH * float(audioRow + 2) - style.ItemSpacing.y;
    const float brandW = DrawBrand();
    // The rows get what the logo leaves, and are cut off there.
    const float leftW = std::max(100 * U(), ImGui::GetWindowWidth() - style.WindowPadding.x - brandW -
                                                style.ItemSpacing.x * 2 - start.x);
    const float labelW = ImGui::CalcTextSize("Driver").x + style.ItemSpacing.x * 2;
    ImGui::SetCursorPos(start);
    ImGui::BeginChild("driver", ImVec2(leftW, barH), ImGuiChildFlags_None,
                      ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoScrollWithMouse | ImGuiWindowFlags_NoBackground);

    ImGui::AlignTextToFramePadding();
    ImGui::TextDisabled("Driver");
    if (ImGui::IsItemHovered() && g_guard == GuardState::kHeld)
        ImGui::SetTooltip("Oxide moves the adapter to its own driver while it runs. When it closes, however it closes\n"
                          "(Task Manager and shutdowns too), the helper service puts Microsoft's driver back.");
    ImGui::SameLine(labelW);
    const char* state = st == DriverHost::State::kRunning    ? "running"
                        : st == DriverHost::State::kStarting ? "starting..."
                        : st == DriverHost::State::kStopping ? "stopping..."
                        : g_takeOver.switching               ? "taking the adapter over..."
                        : busy                               ? "starting..."
                                                             : "stopped";
    ImGui::Text("%s", state);
    if (running && rv.deaf) {
        ImGui::SameLine();
        ImGui::TextDisabled("quiet");
        if (ImGui::IsItemHovered())
            ImGui::SetTooltip("The adapter has received nothing for 30 s, which is normal on a quiet channel.\n"
                              "If a controller won't connect, press Stop, then Start: that resets the adapter.\n"
                              "If it still won't, press Pair and hold the controller's pair button.");
    }
    ImGui::SameLine();
    const bool canSwitch = g_guard == GuardState::kHeld;
    ImGui::BeginDisabled(!stopped || busy || !a.present || !(a.onWinUsb || canSwitch));
    if (ImGui::Button("Start")) {
        g_takeOver.off = false;
        if (canSwitch)
            g_takeOver.tried = false;  // TakeOverStep moves the adapter to WinUSB if need be, and starts it
        else
            StartDriver();
    }
    ImGui::EndDisabled();
    ImGui::SameLine();
    ImGui::BeginDisabled(st != DriverHost::State::kRunning);
    if (ImGui::Button("Stop")) {
        g_takeOver.off = true;  // until Oxide starts again, or Start
        g_driver.RequestStop(false);
    }
    ImGui::SameLine();
    if (ImGui::Button("Stop and turn controllers off")) {
        g_takeOver.off = true;
        g_driver.RequestStop(true);
    }
    ImGui::EndDisabled();
    if (running && g_driver.BusyMs() > 1000) {  // the window shows its last copy meanwhile
        ImGui::SameLine();
        const char* call = g_padCall.load();
        if (call)
            ImGui::TextColored(warn, "driver stuck for %llu s: Windows' %s has not returned", g_driver.BusyMs() / 1000,
                               call);
        else
            ImGui::TextColored(warn, "driver busy for %llu s (see the log)", g_driver.BusyMs() / 1000);
        if (ImGui::IsItemHovered())
            ImGui::SetTooltip("The window keeps working meanwhile. If it never recovers, quit Oxide and start it "
                              "again; quitting won't wait for the stuck call.");
    }

    if (stopped) {  // the rows below say what is wrong, if anything, a row each
        auto say = [&](const std::string& text) {
            ImGui::AlignTextToFramePadding();
            ImGui::SetCursorPosX(labelW);
            const float room = ImGui::GetContentRegionAvail().x;
            ImGui::TextColored(warn, "%s", text.c_str());
            return ImGui::IsItemHovered() && ImGui::CalcTextSize(text.c_str()).x > room;  // cut off
        };
        if (unplugged) {
            say("the adapter is not plugged in");
            if (ImGui::IsItemHovered())
                ImGui::SetTooltip("Oxide looks for the Xbox Wireless Adapter (USB ID 045E:02E6) once a second.");
        } else if (!err.empty() && say(err)) {
            ImGui::SetTooltip("%s", err.c_str());
        }
        if (refused) {
            say("not started by itself: " + g_guardWhy);
            if (ImGui::IsItemHovered())
                ImGui::SetTooltip("Oxide starts its driver by itself once the helper service has said it will put\n"
                                  "Microsoft's driver back when Oxide closes. But %s.\n"
                                  "Install it from an elevated terminal: gipsvc install\n"
                                  "Meanwhile Start works if the adapter is already on WinUSB (gipbind winusb).",
                                  g_guardWhy.c_str());
        }
    }
    ImGui::SetCursorPos(ImVec2(0, rowH * float(audioRow)));
    DrawAudioRows(labelW);
    ImGui::EndChild();
    ImGui::SetCursorPos(ImVec2(start.x, start.y + barH + style.ItemSpacing.y));
}

// How many controllers are connected. With none, whether our driver is running.
std::wstring StatusText(DriverHost::State st, size_t connected) {
    if (connected) return std::to_wstring(connected) + L" Connected";
    return st == DriverHost::State::kRunning ? L"Ready" : L"Stopped";
}

// The main window's title: the app's name, a controller symbol, then the status.
std::wstring MainTitle(DriverHost::State st, size_t connected) {
    return L"Oxide \U0001F3AE " + StatusText(st, connected);
}

// Keeps the models seen and the slots auto-assign filled in, for the next start.
void RememberControllers(const std::vector<ControllerView>& cs, const std::array<SlotView, kSlots>& sv) {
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

void DrawUi() {
    RadioView rv;
    std::vector<ControllerView> cs;
    std::array<SlotView, kSlots> sv = {};
    PollXInput();  // before the driver's side: MatchPlayers relies on that order
    bool running = g_driver.Snapshot(&rv, &cs, &sv);
    g_ui.connected = cs.size();
    if (running) RememberControllers(cs, sv);
    MatchPlayers(sv, running);

    const ImGuiViewport* vp = ImGui::GetMainViewport();
    ImGui::SetNextWindowPos(vp->WorkPos);
    ImGui::SetNextWindowSize(vp->WorkSize);
    ImGui::Begin("main", nullptr,
                 ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoSavedSettings |
                     ImGuiWindowFlags_NoBringToFrontOnFocus | ImGuiWindowFlags_NoScrollbar |
                     ImGuiWindowFlags_NoScrollWithMouse);
    DrawTopBar(rv, running);
    DrawSlots(rv, sv, running);

    // The controllers take the rest. Only they scroll, and only when more are
    // remembered than fit.
    const float bodyH = std::max(120 * U(), ImGui::GetContentRegionAvail().y - ImGui::GetFrameHeightWithSpacing());
    ImGui::BeginChild("controllers", ImVec2(0, bodyH));
    DrawControllers(rv, cs, running);
    ImGui::EndChild();
    // The bottom row: Show log and the log's newest line from the left; Fix
    // doubled controllers, Controllers off on close, Close to tray and Theme at the right, which the line
    // stops short of.
    const ImGuiStyle& style = ImGui::GetStyle();
    const std::string themeLabel = std::string("Theme: ") + kThemes[g_theme].name + "###theme";
    const float themeW = ImGui::CalcTextSize(themeLabel.c_str(), nullptr, true).x + style.FramePadding.x * 2;
    auto tickW = [&](const char* label) {
        return ImGui::GetFrameHeight() + style.ItemInnerSpacing.x + ImGui::CalcTextSize(label).x + style.ItemSpacing.x;
    };
    const float rightX = ImGui::GetWindowWidth() - style.WindowPadding.x - themeW - tickW("Close to tray") -
                         tickW("Controllers off on close") - tickW("Fix doubled controllers");
    if (ImGui::Button(g_ui.logOpen ? "Hide log" : "Show log")) g_ui.logOpen = !g_ui.logOpen;
    // The line fades out over a second once it is 20 s old. The log keeps it.
    const float lineAlpha = std::clamp(21.0f - float(GetTickCount64() - g_ui.logAt) / 1000.0f, 0.0f, 1.0f);
    if (!g_ui.log.empty() && lineAlpha > 0) {  // without the indent it has in the log
        const std::string& line = g_ui.log.back();
        const size_t from = line.find_first_not_of(' ');
        ImGui::SameLine();
        ImGui::AlignTextToFramePadding();
        const ImVec2 at = ImGui::GetCursorScreenPos();
        ImGui::PushClipRect(at, ImVec2(ImGui::GetWindowPos().x + rightX - style.ItemSpacing.x * 2,
                                       at.y + ImGui::GetFrameHeight()), true);
        ImGui::PushStyleVar(ImGuiStyleVar_Alpha, style.Alpha * lineAlpha);
        ImGui::TextDisabled("%s", from == std::string::npos ? "" : line.c_str() + from);
        ImGui::PopStyleVar();
        ImGui::PopClipRect();
    }
    ImGui::SameLine();
    ImGui::SetCursorPosX(rightX);
    if (ImGui::Checkbox("Fix doubled controllers", &g_config.fixDoubled)) {
        SaveConfig();
        FixDoubled();
    }
    if (ImGui::IsItemHovered())
        ImGui::SetTooltip("On: games such as Stardew Valley list each controller once instead of twice. This sets\n"
                          "SDL_JOYSTICK_WGI=0 for your Windows account, and it stays set while Oxide is closed.\n"
                          "Off: Oxide removes it again.\n"
                          "After a change, restart Steam (quit it from its tray icon) and any open game.%s",
                          sdlgames::Read() == sdlgames::Value::kOther
                              ? "\n\nNot in use now: your account already has its own SDL_JOYSTICK_WGI, which Oxide\n"
                                "leaves as it is."
                              : "");
    ImGui::SameLine();
    if (ImGui::Checkbox("Controllers off on close", &g_config.offOnClose)) SaveConfig();
    if (ImGui::IsItemHovered())
        ImGui::SetTooltip("On: the controllers turn off when Oxide quits.\n"
                          "Off: they stay on and look for the adapter, which goes back to Microsoft's driver.\n"
                          "Hiding Oxide in the tray leaves them on either way.");
    ImGui::SameLine();
    if (ImGui::Checkbox("Close to tray", &g_config.closeToTray)) SaveConfig();
    if (ImGui::IsItemHovered())
        ImGui::SetTooltip("On: closing this window only hides it, and the controllers keep working. Oxide's icon beside\n"
                          "the clock opens it again; right-click the icon to quit.\n"
                          "Off: closing this window stops the driver and quits.");
    ImGui::SameLine();
    if (ImGui::Button(themeLabel.c_str())) ImGui::OpenPopup("themes");
    DrawThemeMenu(ImVec2(ImGui::GetItemRectMax().x, ImGui::GetItemRectMin().y));
    DrawCustomize(cs);
    ImGui::End();

    if (g_ui.forgetPending) {
        g_ui.forgetPending = false;
        const Mac m = g_ui.forget;
        int s = SlotOf(m);
        if (s >= 0) Unassign(s);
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

// The two rows above the log's buttons: the radio's figures, and what the
// headphones play. Always two, so that the log doesn't move.
void DrawLogStatus() {
    RadioView rv;
    std::vector<ControllerView> cs;
    std::array<SlotView, kSlots> sv = {};
    const bool running = g_driver.Snapshot(&rv, &cs, &sv);  // its own: the main window may be minimized
    const float labelW = ImGui::GetStyle().WindowPadding.x + ImGui::CalcTextSize("Radio").x +
                         ImGui::GetStyle().ItemSpacing.x * 2;
    auto row = [labelW](const char* label, const std::string& text, bool trouble) {
        ImGui::TextDisabled("%s", label);
        ImGui::SameLine(labelW);
        const float room = ImGui::GetContentRegionAvail().x;
        ImGui::TextColored(Vec(trouble ? T().warn : T().muted), "%s", text.c_str());
        if (ImGui::IsItemHovered() && ImGui::CalcTextSize(text.c_str()).x > room)  // cut off: show it whole
            ImGui::SetTooltip("%s", text.c_str());
    };
    std::string radio = "driver not running";
    if (running) {
        char b[160];
        snprintf(b, sizeof b, "channel %u, %s, %d associations, %d GIP sent, %d game rumbles", unsigned(rv.channel),
                 MacText(rv.addr.data()).c_str(), rv.associations, rv.gipSent, rv.rumblesForwarded);
        radio = b;
    }
    row("Radio", radio, false);

    const bool trouble = NoDummyDevice();
    std::string audio = "nothing playing in the headsets";
    if (trouble)
        audio = "nothing found that plays nowhere: copying Windows' output; pick a device";
    else if (!g_config.headphones)
        audio = "headphones off";
    else if (running && rv.headphones && !rv.headphonesSource.empty())
        audio = !rv.headphonesSwitched          ? rv.headphonesSource
                : rv.headphonesSpeakers.empty() ? "playing in the headsets only"
                                                : "playing in the headsets and on " + rv.headphonesSpeakers;
    row("Audio", audio, trouble);
}

void DrawLogWindow() {
    const ImGuiViewport* vp = ImGui::GetMainViewport();
    ImGui::SetNextWindowPos(vp->WorkPos);
    ImGui::SetNextWindowSize(vp->WorkSize);
    ImGui::Begin("log", nullptr,
                 ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoSavedSettings |
                     ImGuiWindowFlags_NoBringToFrontOnFocus);
    DrawLogStatus();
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
            if (bad) ImGui::PushStyleColor(ImGuiCol_Text, Vec(T().warn));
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
    int theme = -1;  // the theme its context and title bar have
};

Surface g_main, g_logWin;

// The logo for the window: the icon's 256-pixel picture (gipui.rc), cropped to
// the drawing and scaled to the height asked for. One texture, remade when the
// height changes (a move to a screen with another scale).
struct Logo {
    std::vector<uint32_t> art;  // BGRA, opacity not multiplied in; empty: no icon
    int w = 0, h = 0;
    bool tried = false;
    ID3D11ShaderResourceView* srv = nullptr;
    int texW = 0, texH = 0;
};
Logo g_logo;

void LoadLogoArt() {
    g_logo.tried = true;
    HICON icon = static_cast<HICON>(
        LoadImageW(GetModuleHandleW(nullptr), MAKEINTRESOURCEW(1), IMAGE_ICON, 256, 256, LR_DEFAULTCOLOR));
    ICONINFO info = {};
    if (!icon || !GetIconInfo(icon, &info)) {
        if (icon) DestroyIcon(icon);
        return;
    }
    BITMAP bm = {};
    GetObjectW(info.hbmColor, sizeof bm, &bm);
    const int w = bm.bmWidth, h = bm.bmHeight;
    std::vector<uint32_t> px(size_t(w) * size_t(h));
    BITMAPINFO bi = {};
    bi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
    bi.bmiHeader.biWidth = w;
    bi.bmiHeader.biHeight = -h;  // top row first
    bi.bmiHeader.biPlanes = 1;
    bi.bmiHeader.biBitCount = 32;
    HDC dc = GetDC(nullptr);
    const int got = w > 0 && h > 0 ? GetDIBits(dc, info.hbmColor, 0, UINT(h), px.data(), &bi, DIB_RGB_COLORS) : 0;
    ReleaseDC(nullptr, dc);
    if (info.hbmColor) DeleteObject(info.hbmColor);
    if (info.hbmMask) DeleteObject(info.hbmMask);
    DestroyIcon(icon);
    if (got != h) return;
    // Keep only the box around what shows; the icon is square, the drawing is not.
    int x0 = w, y0 = h, x1 = -1, y1 = -1;
    for (int y = 0; y < h; ++y)
        for (int x = 0; x < w; ++x)
            if ((px[size_t(y) * size_t(w) + size_t(x)] >> 24) >= 6) {
                x0 = std::min(x0, x);
                x1 = std::max(x1, x);
                y0 = std::min(y0, y);
                y1 = std::max(y1, y);
            }
    if (x1 < x0) return;
    g_logo.w = x1 - x0 + 1;
    g_logo.h = y1 - y0 + 1;
    g_logo.art.resize(size_t(g_logo.w) * size_t(g_logo.h));
    for (int y = 0; y < g_logo.h; ++y)
        memcpy(&g_logo.art[size_t(y) * size_t(g_logo.w)], &px[size_t(y + y0) * size_t(w) + size_t(x0)],
               size_t(g_logo.w) * 4);
}

// Scales BGRA pixels by averaging every source pixel that a target pixel covers.
// ImGui's own sampler blends only the four nearest, which looks rough when a
// picture shrinks this far. Colour is weighted by opacity, so clear pixels
// don't darken the edges.
std::vector<uint32_t> ScalePixels(const std::vector<uint32_t>& src, int sw, int sh, int dw, int dh) {
    std::vector<uint32_t> out(size_t(dw) * size_t(dh));
    const double fx = double(sw) / dw, fy = double(sh) / dh;
    for (int y = 0; y < dh; ++y) {
        const double ya = y * fy, yb = (y + 1) * fy;
        for (int x = 0; x < dw; ++x) {
            const double xa = x * fx, xb = (x + 1) * fx;
            double sum[4] = {}, area = 0;  // blue, green and red times opacity; opacity
            for (int sy = int(ya); sy < sh && sy < yb; ++sy) {
                const double wy = std::min(yb, sy + 1.0) - std::max(ya, double(sy));
                for (int sx = int(xa); sx < sw && sx < xb; ++sx) {
                    const double wgt = wy * (std::min(xb, sx + 1.0) - std::max(xa, double(sx)));
                    const uint32_t p = src[size_t(sy) * size_t(sw) + size_t(sx)];
                    const double a = (p >> 24) * wgt;
                    sum[0] += (p & 0xFF) * a;
                    sum[1] += ((p >> 8) & 0xFF) * a;
                    sum[2] += ((p >> 16) & 0xFF) * a;
                    sum[3] += a;
                    area += wgt;
                }
            }
            if (sum[3] <= 0 || area <= 0) continue;
            const auto channel = [&](int i) { return uint32_t(std::lround(sum[i] / sum[3])); };
            out[size_t(y) * size_t(dw) + size_t(x)] =
                channel(0) | channel(1) << 8 | channel(2) << 16 | uint32_t(std::lround(sum[3] / area)) << 24;
        }
    }
    return out;
}

ImTextureID LogoTexture(int height, int* width) {
    Logo& l = g_logo;
    if (!l.tried) LoadLogoArt();
    if (l.art.empty() || height <= 0 || !g_device) return 0;
    if (l.texH != height) {
        if (l.srv) l.srv->Release();
        l.srv = nullptr;
        l.texH = height;  // also when it fails, so a failure is not tried again every frame
        l.texW = std::max(1, int(std::lround(double(l.w) * height / l.h)));
        const std::vector<uint32_t> px = ScalePixels(l.art, l.w, l.h, l.texW, height);
        D3D11_TEXTURE2D_DESC td = {};
        td.Width = UINT(l.texW);
        td.Height = UINT(height);
        td.MipLevels = 1;
        td.ArraySize = 1;
        td.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
        td.SampleDesc.Count = 1;
        td.Usage = D3D11_USAGE_IMMUTABLE;
        td.BindFlags = D3D11_BIND_SHADER_RESOURCE;
        const D3D11_SUBRESOURCE_DATA init = {px.data(), UINT(l.texW) * 4, 0};
        ID3D11Texture2D* tex = nullptr;
        if (SUCCEEDED(g_device->CreateTexture2D(&td, &init, &tex))) {
            g_device->CreateShaderResourceView(tex, nullptr, &l.srv);
            tex->Release();
        }
    }
    if (!l.srv) return 0;
    *width = l.texW;
    return ImTextureID(reinterpret_cast<uintptr_t>(l.srv));
}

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

// Sizes; the colours come from the theme (RenderSurface applies it).
void SetupStyle(float scale) {
    ImGuiStyle& style = ImGui::GetStyle();
    style.WindowRounding = 0;
    style.ItemSpacing = ImVec2(8, 6);
    style.FramePadding = ImVec2(8, 4);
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
    if (GetFileAttributesW(L"C:\\Windows\\Fonts\\segoeui.ttf") != INVALID_FILE_ATTRIBUTES) {
        io.Fonts->AddFontFromFileTTF("C:\\Windows\\Fonts\\segoeui.ttf", 17.0f);
        // second: the name beside the logo (MarkFont)
        if (GetFileAttributesW(L"C:\\Windows\\Fonts\\seguisb.ttf") != INVALID_FILE_ATTRIBUTES)
            io.Fonts->AddFontFromFileTTF("C:\\Windows\\Fonts\\seguisb.ttf", 17.0f);
    }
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

// The app's icon, from the exe's own resources (gipui.rc), at the size Windows
// uses for big icons (taskbar, Alt+Tab) or for small ones (title bar).
HICON AppIcon(HINSTANCE inst, bool titleBar) {
    return static_cast<HICON>(LoadImageW(inst, MAKEINTRESOURCEW(1), IMAGE_ICON,
                                         GetSystemMetrics(titleBar ? SM_CXSMICON : SM_CXICON),
                                         GetSystemMetrics(titleBar ? SM_CYSMICON : SM_CYICON), LR_SHARED));
}

// The icon in the tray, beside the clock: there while "Close to tray" is on.
constexpr UINT kTrayMessage = WM_APP + 1;  // what the icon sends the main window
constexpr UINT kTrayOpen = 1, kTrayQuit = 2;  // its menu
struct Tray {
    bool shown = false;
    std::wstring tip;
    ULONGLONG nextTry = 0;
} g_tray;

NOTIFYICONDATAW TrayData() {
    NOTIFYICONDATAW d = {sizeof d};
    d.hWnd = g_main.hwnd;
    d.uID = 1;
    return d;
}

void RemoveTrayIcon() {
    if (!g_tray.shown) return;
    NOTIFYICONDATAW d = TrayData();
    Shell_NotifyIconW(NIM_DELETE, &d);
    g_tray.shown = false;
}

// Shows, updates or removes the icon, as the setting and the status say.
void UpdateTrayIcon() {
    if (!g_config.closeToTray) {
        g_tray.nextTry = 0;
        return RemoveTrayIcon();
    }
    const std::wstring tip = L"Oxide: " + StatusText(g_driver.state(), g_ui.connected);
    if (g_tray.shown && tip == g_tray.tip) return;
    // Without a taskbar it fails, and may take seconds to: not on every frame.
    if (!g_tray.shown && GetTickCount64() < g_tray.nextTry) return;
    NOTIFYICONDATAW d = TrayData();
    d.uFlags = NIF_MESSAGE | NIF_ICON | NIF_TIP | NIF_SHOWTIP;
    d.uCallbackMessage = kTrayMessage;
    d.hIcon = AppIcon(GetModuleHandleW(nullptr), true);
    wcsncpy_s(d.szTip, tip.c_str(), _TRUNCATE);
    g_tray.tip = tip;
    if (g_tray.shown) {
        Shell_NotifyIconW(NIM_MODIFY, &d);
        return;
    }
    g_tray.shown = Shell_NotifyIconW(NIM_ADD, &d);
    g_tray.nextTry = GetTickCount64() + 5000;
    d.uVersion = NOTIFYICON_VERSION_4;
    if (g_tray.shown) Shell_NotifyIconW(NIM_SETVERSION, &d);
}

void OpenFromTray(HWND hwnd) {
    ShowWindow(hwnd, IsIconic(hwnd) ? SW_RESTORE : SW_SHOW);
    SetForegroundWindow(hwnd);
}

void ShowTrayMenu(HWND hwnd, int x, int y) {
    HMENU menu = CreatePopupMenu();
    if (!menu) return;
    AppendMenuW(menu, MF_STRING, kTrayOpen, L"Open Oxide");
    AppendMenuW(menu, MF_STRING, kTrayQuit, L"Quit");
    SetMenuDefaultItem(menu, kTrayOpen, FALSE);
    SetForegroundWindow(hwnd);  // or a click elsewhere would not close the menu
    TrackPopupMenu(menu, TPM_RIGHTBUTTON | TPM_BOTTOMALIGN, x, y, 0, hwnd, nullptr);  // its choice comes as WM_COMMAND
    PostMessageW(hwnd, WM_NULL, 0, 0);
    DestroyMenu(menu);
}

// What Explorer sends every window when it has made a new taskbar, with no
// icons in it yet.
UINT TaskbarCreatedMessage() {
    static const UINT msg = RegisterWindowMessageW(L"TaskbarCreated");
    return msg;
}

// What a second Oxide sends the one already running. The answer, kOpened, is
// how it knows that an older build isn't what it found.
constexpr LRESULT kOpened = 0xC1DE;
UINT OpenMessage() {
    static const UINT msg = RegisterWindowMessageW(L"gipui-open");
    return msg;
}

// Brings up the Oxide that is already running, perhaps in the tray. A second
// one could not use the adapter.
bool OpenRunningOne() {
    HWND other = FindWindowW(L"gipui", nullptr);
    if (!other) return false;
    DWORD pid = 0;
    GetWindowThreadProcessId(other, &pid);
    AllowSetForegroundWindow(pid);
    DWORD_PTR answer = 0;  // none from one that is shutting down or stuck
    return SendMessageTimeoutW(other, OpenMessage(), 0, 0, SMTO_ABORTIFHUNG, 2000, &answer) && LRESULT(answer) == kOpened;
}

LRESULT WINAPI WndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    if (UiHandles(g_main, hwnd, msg, wParam, lParam)) return true;
    if (msg == TaskbarCreatedMessage()) {
        g_tray.shown = false;
        g_tray.nextTry = 0;
        return 0;
    }
    if (msg == OpenMessage()) {
        OpenFromTray(hwnd);
        return kOpened;
    }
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
    case WM_CLOSE:
        if (!g_config.closeToTray) break;
        // Without the icon there would be no way back, so it only minimizes.
        ShowWindow(hwnd, g_tray.shown ? SW_HIDE : SW_MINIMIZE);
        return 0;
    case kTrayMessage:  // notify icon version 4: the event, and where
        if (LOWORD(lParam) == NIN_SELECT || LOWORD(lParam) == NIN_KEYSELECT) OpenFromTray(hwnd);
        if (LOWORD(lParam) == WM_CONTEXTMENU) ShowTrayMenu(hwnd, short(LOWORD(wParam)), short(HIWORD(wParam)));
        return 0;
    case WM_COMMAND:
        if (LOWORD(wParam) == kTrayOpen) OpenFromTray(hwnd);
        if (LOWORD(wParam) == kTrayQuit) DestroyWindow(hwnd);
        return 0;
    case WM_DESTROY:
        RemoveTrayIcon();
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
        g_logWin.hwnd = CreateWindowW(L"gipui-log", L"Log - Oxide", WS_OVERLAPPEDWINDOW, x, y, w, h,
                                      nullptr, nullptr, inst, nullptr);
        if (!g_logWin.hwnd) return false;
        ThemeTitleBar(g_logWin.hwnd, T());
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
    if (s.theme != ThemeShown()) {
        s.theme = ThemeShown();
        ApplyTheme(kThemes[s.theme], ImGui_ImplWin32_GetDpiScaleForHwnd(s.hwnd));
        ThemeTitleBar(s.hwnd, kThemes[s.theme]);
    }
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
    const ImVec4 bg = Vec(kThemes[s.theme].bg);
    const float clear[4] = {bg.x, bg.y, bg.z, 1.0f};
    g_context->OMSetRenderTargets(1, &s.rtv, nullptr);
    g_context->ClearRenderTargetView(s.rtv, clear);
    ImGui_ImplDX11_RenderDrawData(ImGui::GetDrawData());
    s.swap->Present(syncInterval, 0);
}

// Puts the current title on the main window, when it has changed. `drawn` says
// DrawUi ran this frame and counted the controllers. It does not run while the
// window is minimized or in the tray, which is when the taskbar or the tray
// icon shows the status, so they are counted and remembered here then.
void ShowMainTitle(bool drawn) {
    if (!drawn) {
        RadioView rv;
        std::vector<ControllerView> cs;
        std::array<SlotView, kSlots> sv = {};
        if (g_driver.Snapshot(&rv, &cs, &sv)) RememberControllers(cs, sv);
        g_ui.connected = cs.size();
    }
    static std::wstring shown;
    const std::wstring title = MainTitle(g_driver.state(), g_ui.connected);
    if (title == shown) return;
    shown = title;
    SetWindowTextW(g_main.hwnd, title.c_str());
}

}  // namespace

int WINAPI wWinMain(HINSTANCE inst, HINSTANCE, PWSTR, int show) {
    if (OpenRunningOne()) return 0;
    // Windows' virtual pad DLL connects once per process to XboxGipSvc, over
    // COM, and the service keeps the pads' parent device for as long as that
    // connection lives. The connection belongs to the multithreaded apartment,
    // which ended with the driver thread on Stop: the parent device went with
    // it, and pads made after Start had none, so games saw nothing
    // (2026-12-14). Holding the apartment keeps the connection.
    CO_MTA_USAGE_COOKIE mta = nullptr;
    CoIncrementMTAUsage(&mta);
    g_log.Start();
    printf("gipui: elevated=%s\n", gip::IsElevated() ? "yes" : "no");
    KeepProcessResponsive();  // it drives the controllers even when minimized
    LoadConfig();
    FixDoubled();
    g_watch.Start([](bool desktop) { g_driver.Post([desktop](Radio& r) { r.SetDesktop(desktop); }); });

    ImGui_ImplWin32_EnableDpiAwareness();
    WNDCLASSEXW wc = {sizeof wc, CS_CLASSDC, WndProc, 0, 0, inst, AppIcon(inst, false),
                      LoadCursor(nullptr, IDC_ARROW), nullptr, nullptr, L"gipui", AppIcon(inst, true)};
    RegisterClassExW(&wc);
    WNDCLASSEXW lc = wc;
    lc.lpfnWndProc = LogWndProc;
    lc.lpszClassName = L"gipui-log";
    RegisterClassExW(&lc);
    HWND hwnd = CreateWindowW(L"gipui", MainTitle(DriverHost::State::kStopped, 0).c_str(), WS_OVERLAPPEDWINDOW, 80, 60,
                              1600, 1000, nullptr, nullptr, inst, nullptr);
    g_main.hwnd = hwnd;
    // Oxide runs as administrator and Explorer doesn't, so Windows would hold
    // back what Explorer sends.
    ChangeWindowMessageFilterEx(hwnd, TaskbarCreatedMessage(), MSGFLT_ALLOW, nullptr);
    ChangeWindowMessageFilterEx(hwnd, kTrayMessage, MSGFLT_ALLOW, nullptr);
    if (!CreateDevice(hwnd)) {
        MessageBoxW(nullptr, L"Direct3D 11 could not start.", L"Oxide", MB_ICONERROR);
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
    ThemeTitleBar(hwnd, kThemes[g_theme]);
    ShowWindow(hwnd, show);
    UpdateWindow(hwnd);

    IMGUI_CHECKVERSION();
    g_main.ctx = CreateUiContext(hwnd);

    g_adapter.Start();
    AskForGuard();

    bool done = false;
    while (!done) {
        MSG msg;
        while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) {
            TranslateMessage(&msg);
            DispatchMessageW(&msg);
            if (msg.message == WM_QUIT) done = true;
        }
        if (done) break;
        TakeOverStep();
        const size_t logBefore = g_ui.logSeen;
        g_log.Take(&g_ui.log, &g_ui.logSeen);
        if (g_ui.logSeen != logBefore) g_ui.logAt = GetTickCount64();
        if (g_ui.log.size() > 5000) g_ui.log.erase(g_ui.log.begin(), g_ui.log.begin() + long(g_ui.log.size() - 5000));

        // Show or hide the log window as asked, between frames. It goes to the
        // tray and comes back with the main window.
        const bool inTray = !IsWindowVisible(hwnd);
        const bool logWanted = g_ui.logOpen && !inTray;
        const bool logShown = g_logWin.hwnd && IsWindowVisible(g_logWin.hwnd);
        if (logWanted && !logShown) {
            if (!ShowLogWindow(inst)) {
                g_ui.logOpen = false;
                printf("gipui: the log window could not open\n");
            }
        } else if (!logWanted && logShown) {
            ShowWindow(g_logWin.hwnd, SW_HIDE);
        }

        const bool drawMain = !inTray && !IsIconic(hwnd);
        const bool drawLog = logWanted && g_logWin.ctx && !IsIconic(g_logWin.hwnd);
        if (drawMain) RenderSurface(g_main, DrawUi, 1);  // vsync paces the loop
        if (drawLog) RenderSurface(g_logWin, DrawLogWindow, drawMain ? 0 : 1);
        if (!drawMain && !drawLog) Sleep(50);  // both minimized or in the tray: nothing to draw
        ShowMainTitle(drawMain);
        UpdateTrayIcon();
    }

    g_watch.Stop();
    g_driver.RequestStop(g_config.offOnClose);
    // A call into Windows' virtual pad DLL that never returns leaves the driver
    // thread unable to stop. Give it 5 s, and 5 s more for controllers that are
    // slow to turn off, then leave without it rather than linger invisibly with
    // the adapter still open.
    const int tenths = g_config.offOnClose ? 100 : 50;
    for (int i = 0; i < tenths && g_driver.state() != DriverHost::State::kStopped; ++i) Sleep(100);
    const bool stuck = g_driver.state() != DriverHost::State::kStopped;
    DestroyUiContext(g_logWin);
    DestroyUiContext(g_main);
    ReleaseSurface(g_logWin);
    ReleaseSurface(g_main);
    if (g_logo.srv) g_logo.srv->Release();
    if (g_context) g_context->Release();
    if (g_device) g_device->Release();
    if (g_logWin.hwnd) DestroyWindow(g_logWin.hwnd);
    DestroyWindow(hwnd);
    UnregisterClassW(L"gipui-log", inst);
    UnregisterClassW(L"gipui", inst);
    if (stuck) TerminateProcess(GetCurrentProcess(), 1);  // skips joining the stuck thread
    // The virtual pad DLL is unloaded while COM still runs, so that its cleanup
    // can close the connection to XboxGipSvc. Left to the end of the process,
    // that cleanup crashed on every quit (2026-12-14).
    g_driver.Join();
    while (HMODULE m = GetModuleHandleW(L"xboxgipsynthetic.dll"))
        if (!FreeLibrary(m)) break;
    CoDecrementMTAUsage(mta);
    return 0;
}
