// gipvpad: prototype for Windows' built-in virtual Xbox controller
// (xboxgipsynthetic.dll, present since Windows 10 2004). It creates one
// virtual controller, connects it, and drives it with a fixed pattern so
// other programs can check what they see. See tools/gipvpad/README.md.
//
// The DLL is undocumented. Signatures come from GipSyntheticEx (MIT) and from
// reading the DLL's disassembly on Windows 10 19045:
//   CreateController(ULONG type, void** controller)  type must be 0
//   Connect(void* controller)
//   GetDeviceId(void* controller, UINT64* id)        out type assumed
//   SendReport(void* controller, ULONG type, void* buf, ULONG size)
//       type 0: gamepad report, at least 14 bytes; type 1: at least 4 bytes;
//       size at most 0x800; fails with ERROR_NOT_CONNECTED before Connect
//   Disconnect(void* controller), RemoveController(void* controller)
//   RegisterReportCallback(void* controller, LONG kind /* 0 or -1 */, callback, void* context)
//       callback(controller, kind, const BYTE* buf, ULONG size), as observed:
//       kind 0  = rumble from games, 12 bytes: motor mask (0x0F), left
//                 trigger, right trigger, left, right (each 0-100), 7 more bytes
//       kind -1 = 8-byte state message at connect and disconnect
//       The context pointer is not among the first four arguments.
//   AddAudioHeadset(void* controller, callback, void* context)
//       adds a headset (class Windows.Xbox.Input.Headset) as sub-device 1;
//       the callback takes report slot 1, beside rumble (0) and kind -1 (2)
//   SendAudio(void* controller, const void* buf, ULONG size)  size at most 0x800
//   RemoveAudioHeadset(void* controller)

#include "../common/gip.h"

#include <objbase.h>
#include <xinput.h>
// The order matters: mmreg.h needs mmsystem.h, which WIN32_LEAN_AND_MEAN leaves out.
#include <mmsystem.h>
#include <mmreg.h>
#include <audioclient.h>
#include <mmdeviceapi.h>
#include <wrl/client.h>

#include <algorithm>
#include <atomic>
#include <climits>
#include <cmath>
#include <cstdlib>
#include <cwchar>
#include <map>

#pragma comment(lib, "ole32.lib")
#pragma comment(lib, "xinput.lib")

namespace {

using CreateFn = HRESULT (*)(ULONG, void**);
using HandleFn = HRESULT (*)(void*);
using DeviceIdFn = HRESULT (*)(void*, UINT64*);
using SendFn = HRESULT (*)(void*, ULONG, void*, ULONG);
// (pad, kind, callback, context). kind is 0 or -1; the DLL keeps one callback
// and context per kind and sizes a buffer for it (12 bytes for kind 0, 8 for
// kind -1). The callback is declared with four raw arguments so the probe can
// log them; they turned out to be (controller, kind, buffer, size).
using ProbeCallback = HRESULT (*)(ULONG_PTR, ULONG_PTR, ULONG_PTR, ULONG_PTR);
using RegisterFn = HRESULT (*)(void*, LONG, ProbeCallback, void*);
using AddHeadsetFn = HRESULT (*)(void*, ProbeCallback, void*);
using SendAudioFn = HRESULT (*)(void*, const void*, ULONG);

struct Synthetic {
    CreateFn create = nullptr;
    HandleFn connect = nullptr, disconnect = nullptr, remove = nullptr;
    DeviceIdFn deviceId = nullptr;
    SendFn send = nullptr;
    RegisterFn registerCallback = nullptr;
    // Only --audio needs these.
    AddHeadsetFn addHeadset = nullptr;
    HandleFn removeHeadset = nullptr;
    SendAudioFn sendAudio = nullptr;
};

bool g_probeCallbacks = false;
int g_forwardSlot = -1;  // XInput slot of a real controller to receive the virtual pad's rumble

// Kind-0 callback for --forward-rumble. Buffer: motor mask, left trigger,
// right trigger, left, right, each motor 0-100. XInput has no trigger motors,
// so only the two main motors are forwarded.
HRESULT ForwardRumble(ULONG_PTR, ULONG_PTR kind, ULONG_PTR buf, ULONG_PTR size) {
    if (kind != 0 || size < 5 || !buf) return S_OK;
    const uint8_t* b = reinterpret_cast<const uint8_t*>(buf);
    auto toXInput = [](uint8_t pct) { return WORD(pct >= 100 ? 65535 : pct * 65535u / 100); };
    XINPUT_VIBRATION vib = {toXInput(b[3]), toXInput(b[4])};
    DWORD r = XInputSetState(DWORD(g_forwardSlot), &vib);
    SYSTEMTIME t;
    GetLocalTime(&t);
    printf("  %02u:%02u:%02u.%03u rumble left %3u%% right %3u%% (triggers %u%%/%u%%) -> slot %d: %s\n", t.wHour,
           t.wMinute, t.wSecond, t.wMilliseconds, b[3], b[4], b[1], b[2], g_forwardSlot,
           r == ERROR_SUCCESS ? "ok" : gip::ErrorText(r).c_str());
    return S_OK;
}

// --- Callback probe -------------------------------------------------------
// The callback's signature is unknown. On x64 the first four arguments travel
// in registers and the caller cleans up, so a four-argument function can log
// whatever the DLL passes. Arguments that point at readable memory get their
// first bytes dumped; nothing else is dereferenced.

struct CallbackTag {
    const char* name;
};
CallbackTag g_tagKind0{"kind 0"};
CallbackTag g_tagKindMinus1{"kind -1"};
CallbackTag g_tagAudio{"audio"};

// How many of the n bytes at p can be read, stopping at the end of p's memory region.
size_t ReadableBytes(ULONG_PTR p, size_t n) {
    if (p < 0x10000) return 0;
    MEMORY_BASIC_INFORMATION mbi;
    if (!VirtualQuery(reinterpret_cast<void*>(p), &mbi, sizeof mbi) || mbi.State != MEM_COMMIT) return 0;
    DWORD readable = PAGE_READONLY | PAGE_READWRITE | PAGE_WRITECOPY | PAGE_EXECUTE_READ | PAGE_EXECUTE_READWRITE |
                     PAGE_EXECUTE_WRITECOPY;
    if (!(mbi.Protect & readable) || (mbi.Protect & PAGE_GUARD)) return 0;
    ULONG_PTR end = reinterpret_cast<ULONG_PTR>(mbi.BaseAddress) + mbi.RegionSize;
    return p + n > end ? size_t(end - p) : n;
}

std::string DumpIfReadable(ULONG_PTR p, size_t n) {
    n = ReadableBytes(p, n);
    std::string s;
    for (size_t i = 0; i < n; ++i) {
        char b[4];
        snprintf(b, sizeof b, "%02x ", reinterpret_cast<const uint8_t*>(p)[i]);
        s += b;
    }
    return s;
}

std::string DescribeArg(ULONG_PTR v) {
    char b[64];
    if (v == reinterpret_cast<ULONG_PTR>(&g_tagKind0) || v == reinterpret_cast<ULONG_PTR>(&g_tagKindMinus1) ||
        v == reinterpret_cast<ULONG_PTR>(&g_tagAudio)) {
        snprintf(b, sizeof b, "<our context: %s>", reinterpret_cast<CallbackTag*>(v)->name);
        return b;
    }
    if (v < 0x10000) {
        snprintf(b, sizeof b, "%llu", static_cast<unsigned long long>(v));
        return b;
    }
    snprintf(b, sizeof b, "0x%llX", static_cast<unsigned long long>(v));
    std::string bytes = DumpIfReadable(v, 24);
    return bytes.empty() ? std::string(b) : std::string(b) + " -> [ " + bytes + "]";
}

HRESULT ProbeReportCallback(ULONG_PTR a, ULONG_PTR b, ULONG_PTR c, ULONG_PTR d) {
    SYSTEMTIME t;
    GetLocalTime(&t);
    printf("  CALLBACK %02u:%02u:%02u.%03u\n    arg1 %s\n    arg2 %s\n    arg3 %s\n    arg4 %s\n", t.wHour, t.wMinute,
           t.wSecond, t.wMilliseconds, DescribeArg(a).c_str(), DescribeArg(b).c_str(), DescribeArg(c).c_str(),
           DescribeArg(d).c_str());
    return S_OK;
}

template <typename T>
T ProcAs(HMODULE m, const char* name) {
    return reinterpret_cast<T>(reinterpret_cast<void*>(GetProcAddress(m, name)));
}

bool Load(Synthetic& s) {
    HMODULE m = LoadLibraryW(L"xboxgipsynthetic.dll");
    if (!m) return false;
    s.create = ProcAs<CreateFn>(m, "SyntheticController_CreateController");
    s.connect = ProcAs<HandleFn>(m, "SyntheticController_Connect");
    s.disconnect = ProcAs<HandleFn>(m, "SyntheticController_Disconnect");
    s.remove = ProcAs<HandleFn>(m, "SyntheticController_RemoveController");
    s.deviceId = ProcAs<DeviceIdFn>(m, "SyntheticController_GetDeviceId");
    s.send = ProcAs<SendFn>(m, "SyntheticController_SendReport");
    s.registerCallback = ProcAs<RegisterFn>(m, "SyntheticController_RegisterReportCallback");
    s.addHeadset = ProcAs<AddHeadsetFn>(m, "SyntheticController_AddAudioHeadset");
    s.removeHeadset = ProcAs<HandleFn>(m, "SyntheticController_RemoveAudioHeadset");
    s.sendAudio = ProcAs<SendAudioFn>(m, "SyntheticController_SendAudio");
    return s.create && s.connect && s.disconnect && s.remove && s.deviceId && s.send && s.registerCallback;
}

std::string Hr(HRESULT hr) {
    char b[24];
    snprintf(b, sizeof b, "0x%08lX", static_cast<unsigned long>(hr));
    if (SUCCEEDED(hr)) return std::string(b) + " (ok)";
    std::string text = gip::ErrorText(DWORD(hr));  // "error N: message"
    size_t colon = text.find(": ");
    return std::string(b) + (colon == std::string::npos ? "" : " " + text.substr(colon + 2));
}

void Put16(uint8_t* p, uint16_t v) {
    p[0] = uint8_t(v);
    p[1] = uint8_t(v >> 8);
}

struct Pattern {
    uint16_t buttons, lt, rt;
    int16_t lx, ly, rx, ry;
};

// A 4-second cycle: A held for the first half, B for the second; left
// trigger ramps up while the right ramps down; left stick circles; right
// stick stays at (+10000, -10000) so a reader can check exact values.
Pattern PatternAt(ULONGLONG ms) {
    constexpr double kTwoPi = 6.283185307179586;
    double phase = double(ms % 4000) / 4000.0;
    Pattern p;
    p.buttons = phase < 0.5 ? 0x0010 : 0x0020;  // GIP: A = 0x10, B = 0x20
    p.lt = uint16_t(phase * 1023.0);
    p.rt = uint16_t(1023 - p.lt);
    p.lx = int16_t(20000.0 * std::cos(kTwoPi * phase));
    p.ly = int16_t(20000.0 * std::sin(kTwoPi * phase));
    p.rx = 10000;
    p.ry = -10000;
    return p;
}

// GIP gamepad input report: buttons, LT, RT (0-1023), LX, LY, RX, RY.
void Encode(const Pattern& p, uint8_t* r) {
    Put16(r + 0, p.buttons);
    Put16(r + 2, p.lt);
    Put16(r + 4, p.rt);
    Put16(r + 6, uint16_t(p.lx));
    Put16(r + 8, uint16_t(p.ly));
    Put16(r + 10, uint16_t(p.rx));
    Put16(r + 12, uint16_t(p.ry));
}

// One full lifetime of a virtual controller: create, connect, drive, remove.
// Returns the number of failed reports, or -1 if setup failed.
int RunCycle(const Synthetic& s, int seconds) {
    void* pad = nullptr;
    HRESULT hr = s.create(0, &pad);
    printf("CreateController(0)  -> %s, handle %p\n", Hr(hr).c_str(), pad);
    if (FAILED(hr)) return -1;

    if (g_forwardSlot >= 0) {
        hr = s.registerCallback(pad, 0, ForwardRumble, nullptr);
        printf("RegisterReportCallback(kind 0, forward to slot %d) -> %s\n", g_forwardSlot, Hr(hr).c_str());
    } else if (g_probeCallbacks) {
        hr = s.registerCallback(pad, 0, ProbeReportCallback, &g_tagKind0);
        printf("RegisterReportCallback(kind 0)  -> %s\n", Hr(hr).c_str());
    }
    if (g_probeCallbacks) {
        hr = s.registerCallback(pad, -1, ProbeReportCallback, &g_tagKindMinus1);
        printf("RegisterReportCallback(kind -1) -> %s\n", Hr(hr).c_str());
    }

    hr = s.connect(pad);
    printf("Connect              -> %s\n", Hr(hr).c_str());
    if (FAILED(hr)) {
        s.remove(pad);
        return -1;
    }

    UINT64 id = 0;
    hr = s.deviceId(pad, &id);
    printf("GetDeviceId          -> %s, id %s\n", Hr(hr).c_str(), gip::IdText(id).c_str());

    printf("Sending the pattern for %d s (A/B alternate every 2 s, RS fixed at +10000,-10000)\n", seconds);
    ULONGLONG start = GetTickCount64(), nextPrint = 0;
    unsigned sent = 0, failed = 0;
    HRESULT lastFail = S_OK;
    for (;;) {
        ULONGLONG ms = GetTickCount64() - start;
        if (ms >= ULONGLONG(seconds) * 1000) break;
        Pattern p = PatternAt(ms);
        uint8_t report[14];
        Encode(p, report);
        hr = s.send(pad, 0, report, sizeof report);
        if (SUCCEEDED(hr)) {
            ++sent;
        } else {
            ++failed;
            lastFail = hr;
        }
        if (ms >= nextPrint) {
            printf("  t=%5.1fs sent %u failed %u%s  %s LT %4u RT %4u LS(%+6d,%+6d) RS(%+6d,%+6d)\n", ms / 1000.0, sent,
                   failed, failed ? (" last " + Hr(lastFail)).c_str() : "", p.buttons == 0x10 ? "A" : "B", p.lt,
                   p.rt, p.lx, p.ly, p.rx, p.ry);
            nextPrint += 2000;
        }
        Sleep(16);
    }

    printf("Disconnect           -> %s\n", Hr(s.disconnect(pad)).c_str());
    printf("RemoveController     -> %s\n", Hr(s.remove(pad)).c_str());
    if (g_forwardSlot >= 0) {  // never leave the real controller buzzing
        XINPUT_VIBRATION stop = {0, 0};
        XInputSetState(DWORD(g_forwardSlot), &stop);
    }
    printf("Cycle done: %u reports sent, %u failed.\n", sent, failed);
    return int(failed);
}

// --- Virtual headset (--audio) --------------------------------------------
// Adds a headset to a virtual pad and checks three things: whether Windows
// makes sound devices for it, whether audio played to the playback device
// reaches our callback, and whether audio passed to SendAudio comes out of the
// recording device. The callback's arguments are assumed to be (controller,
// kind, buffer, size) like the report callbacks; the first calls are printed
// in full so the assumption can be checked.

using Microsoft::WRL::ComPtr;

struct AudioStats {
    std::atomic<unsigned> calls{0};
    std::atomic<unsigned long long> bytes{0};
    std::atomic<unsigned> minSize{UINT_MAX}, maxSize{0};
    std::atomic<int> peak{0};  // largest |sample| since the last report, reading buffers as 16-bit samples
};
AudioStats g_audio;
FILE* g_audioDump = nullptr;  // --audio-dump: each buffer as a u32 length, then the bytes
constexpr unsigned kAudioCallsShown = 6;

HRESULT AudioProbe(ULONG_PTR a, ULONG_PTR b, ULONG_PTR c, ULONG_PTR d) {
    unsigned n = ++g_audio.calls;
    if (n <= kAudioCallsShown) ProbeReportCallback(a, b, c, d);
    if (d == 0 || d > 0x1000 || ReadableBytes(c, size_t(d)) != size_t(d)) return S_OK;
    const uint8_t* buf = reinterpret_cast<const uint8_t*>(c);
    unsigned size = unsigned(d);
    g_audio.bytes += size;
    unsigned v = g_audio.minSize.load();
    while (size < v && !g_audio.minSize.compare_exchange_weak(v, size)) {
    }
    v = g_audio.maxSize.load();
    while (size > v && !g_audio.maxSize.compare_exchange_weak(v, size)) {
    }
    int peak = 0;
    for (unsigned i = 0; i + 1 < size; i += 2) peak = std::max(peak, std::abs(int(int16_t(gip::Rd16(buf + i)))));
    int p = g_audio.peak.load();
    while (peak > p && !g_audio.peak.compare_exchange_weak(p, peak)) {
    }
    if (g_audioDump) {
        uint32_t len = size;
        fwrite(&len, sizeof len, 1, g_audioDump);
        fwrite(buf, 1, size, g_audioDump);
    }
    return S_OK;
}

void PrintAudioStats(const char* when) {
    static unsigned lastCalls = 0;
    static unsigned long long lastBytes = 0;
    unsigned calls = g_audio.calls;
    unsigned long long bytes = g_audio.bytes;
    unsigned lo = g_audio.minSize, hi = g_audio.maxSize;
    int peak = g_audio.peak.exchange(0);
    char sizes[32] = "-";
    if (lo != UINT_MAX) snprintf(sizes, sizeof sizes, "%u-%u", lo, hi);
    printf("  [%s] headset callback: %u calls (+%u), %llu bytes (+%llu), sizes %s, peak %d\n", when, calls,
           calls - lastCalls, bytes, bytes - lastBytes, sizes, peak);
    lastCalls = calls;
    lastBytes = bytes;
}

// Sound devices, by endpoint ID.
struct Endpoint {
    std::wstring name;
    bool render = true;
    DWORD state = 0;
};
using EndpointMap = std::map<std::wstring, Endpoint>;

// PKEY_Device_FriendlyName, spelled out to avoid INITGUID.
const PROPERTYKEY kFriendlyName = {{0xa45c254e, 0xdf1c, 0x4efd, {0x80, 0x20, 0x67, 0xd1, 0x46, 0xa8, 0x50, 0xe0}}, 14};

EndpointMap ListEndpoints(IMMDeviceEnumerator* en) {
    EndpointMap out;
    ComPtr<IMMDeviceCollection> all;
    if (FAILED(en->EnumAudioEndpoints(eAll, DEVICE_STATEMASK_ALL, &all))) return out;
    UINT n = 0;
    all->GetCount(&n);
    for (UINT i = 0; i < n; ++i) {
        ComPtr<IMMDevice> dev;
        LPWSTR id = nullptr;
        if (FAILED(all->Item(i, &dev)) || FAILED(dev->GetId(&id))) continue;
        Endpoint ep;
        dev->GetState(&ep.state);
        ComPtr<IMMEndpoint> mm;
        EDataFlow flow = eRender;
        if (SUCCEEDED(dev.As(&mm))) mm->GetDataFlow(&flow);
        ep.render = flow == eRender;
        ComPtr<IPropertyStore> props;
        if (SUCCEEDED(dev->OpenPropertyStore(STGM_READ, &props))) {
            PROPVARIANT pv;
            PropVariantInit(&pv);
            if (SUCCEEDED(props->GetValue(kFriendlyName, &pv)) && pv.vt == VT_LPWSTR) ep.name = pv.pwszVal;
            PropVariantClear(&pv);
        }
        out[id] = ep;
        CoTaskMemFree(id);
    }
    return out;
}

const char* StateText(DWORD state) {
    switch (state) {
        case DEVICE_STATE_ACTIVE: return "active";
        case DEVICE_STATE_DISABLED: return "disabled";
        case DEVICE_STATE_NOTPRESENT: return "not present";
        case DEVICE_STATE_UNPLUGGED: return "unplugged";
        default: return "?";
    }
}

// Prints endpoints that appeared, vanished or changed state since `known`,
// then makes `known` current. Active new endpoints are returned through
// render/capture.
void ReportEndpointChanges(EndpointMap& known, const EndpointMap& now, ULONGLONG since, std::wstring* render,
                           std::wstring* capture) {
    double t = (GetTickCount64() - since) / 1000.0;
    for (const auto& [id, ep] : now) {
        auto old = known.find(id);
        if (old != known.end() && old->second.state == ep.state) continue;
        printf("  +%.2fs %s endpoint \"%ls\": %s -> %s\n    %ls\n", t, ep.render ? "playback" : "recording",
               ep.name.c_str(), old == known.end() ? "new" : StateText(old->second.state), StateText(ep.state),
               id.c_str());
        if (ep.state == DEVICE_STATE_ACTIVE) *(ep.render ? render : capture) = id;
    }
    for (const auto& [id, ep] : known)
        if (!now.count(id))
            printf("  +%.2fs %s endpoint \"%ls\" is gone\n", t, ep.render ? "playback" : "recording", ep.name.c_str());
    known = now;
}

std::wstring DefaultPlayback(IMMDeviceEnumerator* en) {
    ComPtr<IMMDevice> dev;
    LPWSTR id = nullptr;
    if (FAILED(en->GetDefaultAudioEndpoint(eRender, eConsole, &dev)) || FAILED(dev->GetId(&id))) return L"";
    std::wstring s = id;
    CoTaskMemFree(id);
    return s;
}

// KSDATAFORMAT_SUBTYPE_IEEE_FLOAT and _PCM, spelled out to avoid ksmedia.h's INITGUID needs.
const GUID kSubtypeFloat = {0x00000003, 0x0000, 0x0010, {0x80, 0x00, 0x00, 0xaa, 0x00, 0x38, 0x9b, 0x71}};
const GUID kSubtypePcm = {0x00000001, 0x0000, 0x0010, {0x80, 0x00, 0x00, 0xaa, 0x00, 0x38, 0x9b, 0x71}};

enum class Samples { Unsupported, Float32, Int16, Int32 };

Samples SamplesOf(const WAVEFORMATEX* wf) {
    WORD tag = wf->wFormatTag;
    if (tag == WAVE_FORMAT_EXTENSIBLE) {
        const GUID& sub = reinterpret_cast<const WAVEFORMATEXTENSIBLE*>(wf)->SubFormat;
        tag = sub == kSubtypeFloat ? WAVE_FORMAT_IEEE_FLOAT : sub == kSubtypePcm ? WAVE_FORMAT_PCM : 0;
    }
    if (tag == WAVE_FORMAT_IEEE_FLOAT && wf->wBitsPerSample == 32) return Samples::Float32;
    if (tag == WAVE_FORMAT_PCM && wf->wBitsPerSample == 16) return Samples::Int16;
    if (tag == WAVE_FORMAT_PCM && wf->wBitsPerSample == 32) return Samples::Int32;
    return Samples::Unsupported;
}

void PrintFormat(const char* what, const WAVEFORMATEX* wf) {
    Samples k = SamplesOf(wf);
    printf("  %s format: %lu Hz, %u channel(s), %u-bit %s\n", what, wf->nSamplesPerSec, wf->nChannels,
           wf->wBitsPerSample,
           k == Samples::Float32 ? "float" : k == Samples::Unsupported ? "(unsupported here)" : "integer");
}

// A shared-mode stream on one endpoint. The mix format is what Windows feeds
// the endpoint after its own mixing and resampling.
struct Stream {
    ComPtr<IAudioClient> client;
    WAVEFORMATEX* wf = nullptr;
    Samples samples = Samples::Unsupported;
    UINT32 frames = 0;
    ~Stream() { CoTaskMemFree(wf); }
};

bool OpenStream(IMMDeviceEnumerator* en, const std::wstring& id, Stream& st) {
    ComPtr<IMMDevice> dev;
    HRESULT hr = en->GetDevice(id.c_str(), &dev);
    if (SUCCEEDED(hr)) hr = dev->Activate(__uuidof(IAudioClient), CLSCTX_ALL, nullptr, &st.client);
    if (SUCCEEDED(hr)) hr = st.client->GetMixFormat(&st.wf);
    if (FAILED(hr)) {
        printf("  Cannot open the endpoint: %s\n", Hr(hr).c_str());
        return false;
    }
    PrintFormat("Mix", st.wf);
    st.samples = SamplesOf(st.wf);
    if (st.samples == Samples::Unsupported) return false;
    hr = st.client->Initialize(AUDCLNT_SHAREMODE_SHARED, 0, 2000000 /* 200 ms */, 0, st.wf, nullptr);
    if (SUCCEEDED(hr)) hr = st.client->GetBufferSize(&st.frames);
    if (FAILED(hr)) printf("  IAudioClient::Initialize -> %s\n", Hr(hr).c_str());
    return SUCCEEDED(hr);
}

// One sample of the test tone: 440 Hz on the first channel, 660 Hz on the
// rest, at a quarter of full scale.
double ToneAt(UINT64 frame, unsigned channel, unsigned rate) {
    constexpr double kTwoPi = 6.283185307179586;
    double hz = channel == 0 ? 440.0 : 660.0;
    return 0.25 * std::sin(kTwoPi * hz * double(frame % (UINT64(rate) * 10)) / rate);
}

// Plays the tone to a playback endpoint for `ms` while reporting what the
// headset callback receives.
void PlayTone(IMMDeviceEnumerator* en, const std::wstring& id, int ms) {
    Stream st;
    if (!OpenStream(en, id, st)) return;
    ComPtr<IAudioRenderClient> out;
    HRESULT hr = st.client->GetService(IID_PPV_ARGS(&out));
    if (SUCCEEDED(hr)) hr = st.client->Start();
    if (FAILED(hr)) {
        printf("  Cannot start playback: %s\n", Hr(hr).c_str());
        return;
    }
    const unsigned rate = st.wf->nSamplesPerSec, channels = st.wf->nChannels;
    const UINT64 total = UINT64(rate) * UINT64(ms) / 1000;
    UINT64 written = 0;
    ULONGLONG nextPrint = GetTickCount64() + 1000;
    while (written < total) {
        UINT32 padding = 0;
        st.client->GetCurrentPadding(&padding);
        UINT32 n = UINT32(std::min<UINT64>(st.frames - padding, total - written));
        BYTE* data = nullptr;
        if (n && SUCCEEDED(out->GetBuffer(n, &data))) {
            for (UINT32 f = 0; f < n; ++f)
                for (unsigned c = 0; c < channels; ++c) {
                    double v = ToneAt(written + f, c, rate);
                    size_t i = size_t(f) * channels + c;
                    if (st.samples == Samples::Float32) reinterpret_cast<float*>(data)[i] = float(v);
                    else if (st.samples == Samples::Int16) reinterpret_cast<int16_t*>(data)[i] = int16_t(v * 32767);
                    else reinterpret_cast<int32_t*>(data)[i] = int32_t(v * 2147483647.0);
                }
            out->ReleaseBuffer(n, 0);
            written += n;
        }
        if (GetTickCount64() >= nextPrint) {
            PrintAudioStats("tone");
            nextPrint += 1000;
        }
        Sleep(10);
    }
    Sleep(300);  // let the buffer drain
    st.client->Stop();
    PrintAudioStats("tone end");
}

// Peak of one capture packet as a fraction of full scale.
double PacketPeak(const BYTE* data, UINT32 frames, const Stream& st) {
    size_t n = size_t(frames) * st.wf->nChannels;
    double peak = 0;
    for (size_t i = 0; i < n; ++i) {
        double v = st.samples == Samples::Float32 ? reinterpret_cast<const float*>(data)[i]
                   : st.samples == Samples::Int16 ? reinterpret_cast<const int16_t*>(data)[i] / 32768.0
                                                  : reinterpret_cast<const int32_t*>(data)[i] / 2147483648.0;
        peak = std::max(peak, std::fabs(v));
    }
    return peak;
}

// Passes `ms` of the tone to SendAudio as 48 kHz 16-bit stereo, one 8 ms
// packet (1536 bytes) at a time; GIP's audio interval is 8 ms. If there is a
// recording endpoint, it is read at the same time to see what comes out.
void SendToneUp(const Synthetic& s, void* pad, IMMDeviceEnumerator* en, const std::wstring& captureId, int ms) {
    Stream st;
    ComPtr<IAudioCaptureClient> in;
    bool capturing = false;
    if (!captureId.empty() && OpenStream(en, captureId, st)) {
        HRESULT hr = st.client->GetService(IID_PPV_ARGS(&in));
        if (SUCCEEDED(hr)) hr = st.client->Start();
        capturing = SUCCEEDED(hr);
        if (!capturing) printf("  Cannot start recording: %s\n", Hr(hr).c_str());
    }
    constexpr unsigned kRate = 48000, kFrames = kRate / 125;  // 384 frames = 8 ms
    int16_t packet[kFrames * 2];
    UINT64 frame = 0;
    unsigned sent = 0, failed = 0, packets = 0, silent = 0;
    HRESULT lastFail = S_OK;
    double peak = 0;
    ULONGLONG start = GetTickCount64(), nextPrint = start + 1000;
    for (;;) {
        ULONGLONG elapsed = GetTickCount64() - start;
        if (elapsed >= ULONGLONG(ms)) break;
        while ((sent + failed) * 8ull <= elapsed) {
            for (unsigned f = 0; f < kFrames; ++f, ++frame)
                for (unsigned c = 0; c < 2; ++c) packet[f * 2 + c] = int16_t(ToneAt(frame, c, kRate) * 32767);
            HRESULT hr = s.sendAudio(pad, packet, sizeof packet);
            if (SUCCEEDED(hr)) {
                ++sent;
            } else {
                ++failed;
                lastFail = hr;
            }
        }
        if (capturing) {
            UINT32 next = 0;
            while (SUCCEEDED(in->GetNextPacketSize(&next)) && next) {
                BYTE* data = nullptr;
                UINT32 frames = 0;
                DWORD flags = 0;
                if (FAILED(in->GetBuffer(&data, &frames, &flags, nullptr, nullptr))) break;
                ++packets;
                if (flags & AUDCLNT_BUFFERFLAGS_SILENT) ++silent;
                else peak = std::max(peak, PacketPeak(data, frames, st));
                in->ReleaseBuffer(frames);
            }
        }
        if (GetTickCount64() >= nextPrint) {
            printf("  [send] SendAudio ok %u, failed %u%s", sent, failed,
                   failed ? (" (last " + Hr(lastFail) + ")").c_str() : "");
            if (capturing) printf("; recording: %u packets, %u flagged silent, peak %.3f", packets, silent, peak);
            printf("\n");
            peak = 0;
            nextPrint += 1000;
        }
        Sleep(2);
    }
    if (capturing) st.client->Stop();
}

// Returns 0 on success, -1 if the pad could not be set up.
int RunAudio(const Synthetic& s, int holdSeconds) {
    if (!s.addHeadset || !s.removeHeadset || !s.sendAudio) {
        printf("This xboxgipsynthetic.dll has no headset exports.\n");
        return -1;
    }
    ComPtr<IMMDeviceEnumerator> en;
    HRESULT hr = CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL, IID_PPV_ARGS(&en));
    if (FAILED(hr)) {
        printf("Cannot list sound devices: %s\n", Hr(hr).c_str());
        return -1;
    }

    void* pad = nullptr;
    hr = s.create(0, &pad);
    printf("CreateController(0)  -> %s, handle %p\n", Hr(hr).c_str(), pad);
    if (FAILED(hr)) return -1;
    if (g_probeCallbacks) {
        printf("RegisterReportCallback(kind 0)  -> %s\n", Hr(s.registerCallback(pad, 0, ProbeReportCallback, &g_tagKind0)).c_str());
        printf("RegisterReportCallback(kind -1) -> %s\n",
               Hr(s.registerCallback(pad, -1, ProbeReportCallback, &g_tagKindMinus1)).c_str());
    }
    hr = s.connect(pad);
    printf("Connect              -> %s\n", Hr(hr).c_str());
    if (FAILED(hr)) {
        s.remove(pad);
        return -1;
    }
    UINT64 id = 0;
    s.deviceId(pad, &id);
    printf("GetDeviceId          -> id %s\n", gip::IdText(id).c_str());
    uint8_t neutral[14] = {};
    s.send(pad, 0, neutral, sizeof neutral);

    EndpointMap known = ListEndpoints(en.Get());
    std::wstring defaultBefore = DefaultPlayback(en.Get());
    printf("%zu sound endpoints known before the headset (all states).\n", known.size());

    hr = s.addHeadset(pad, AudioProbe, &g_tagAudio);
    printf("AddAudioHeadset      -> %s\n", Hr(hr).c_str());
    if (SUCCEEDED(hr)) {
        std::wstring render, capture;
        ULONGLONG added = GetTickCount64();
        printf("Waiting up to 10 s for sound endpoints:\n");
        while (GetTickCount64() - added < 10000 && (render.empty() || capture.empty())) {
            Sleep(250);
            ReportEndpointChanges(known, ListEndpoints(en.Get()), added, &render, &capture);
        }
        std::wstring defaultNow = DefaultPlayback(en.Get());
        printf("Default playback device %s.\n", defaultNow == defaultBefore ? "unchanged" : "CHANGED to the new one");
        PrintAudioStats("idle");
        Sleep(1000);
        PrintAudioStats("idle, 1 s later");

        if (!render.empty()) {
            printf("Playing 440 Hz left / 660 Hz right to the playback endpoint for 4 s:\n");
            PlayTone(en.Get(), render, 4000);
        } else {
            printf("No playback endpoint appeared; skipping the tone.\n");
        }
        printf("Sending 4 s of the tone through SendAudio%s:\n",
               capture.empty() ? " (no recording endpoint to check it)" : ", recording the endpoint");
        SendToneUp(s, pad, en.Get(), capture, 4000);

        if (holdSeconds > 0) {
            printf("Holding the headset for %d s so other programs can use it.\n", holdSeconds);
            for (int i = 0; i < holdSeconds; i += 2) {
                Sleep(2000);
                PrintAudioStats("hold");
            }
        }
        hr = s.removeHeadset(pad);
        printf("RemoveAudioHeadset   -> %s\n", Hr(hr).c_str());
        ULONGLONG removed = GetTickCount64();
        std::wstring ignore1, ignore2;
        while (GetTickCount64() - removed < 3000) {
            Sleep(250);
            ReportEndpointChanges(known, ListEndpoints(en.Get()), removed, &ignore1, &ignore2);
        }
        PrintAudioStats("after removal");
    }
    printf("Disconnect           -> %s\n", Hr(s.disconnect(pad)).c_str());
    printf("RemoveController     -> %s\n", Hr(s.remove(pad)).c_str());
    return 0;
}

}  // namespace

int wmain(int argc, wchar_t** argv) {
    int seconds = 20, cycles = 1;
    bool audio = false;
    const wchar_t* dumpPath = nullptr;
    for (int i = 1; i < argc; ++i) {
        std::wstring a = argv[i];
        if (a == L"--audio") {
            audio = true;
        } else if (a == L"--audio-dump" && i + 1 < argc) {
            audio = true;
            dumpPath = argv[++i];
        } else if (a == L"--seconds" && i + 1 < argc) {
            seconds = _wtoi(argv[++i]);
        } else if (a == L"--cycles" && i + 1 < argc) {
            cycles = _wtoi(argv[++i]);
        } else if (a == L"--callbacks") {
            g_probeCallbacks = true;
        } else if (a == L"--forward-rumble" && i + 1 < argc) {
            g_forwardSlot = _wtoi(argv[++i]);
            if (g_forwardSlot < 0 || g_forwardSlot > 3) {
                printf("--forward-rumble takes an XInput slot, 0-3.\n");
                return 2;
            }
        } else {
            printf(
                "Usage: gipvpad [--seconds N] [--cycles N] [--callbacks] [--forward-rumble <slot>]\n"
                "       gipvpad --audio [--audio-dump <file>] [--seconds N] [--callbacks]\n"
                "  defaults: 20 s, 1 cycle. --forward-rumble sends the virtual pad's rumble to the\n"
                "  real controller in that XInput slot. --audio adds a virtual headset, tests it,\n"
                "  then holds it for --seconds; --audio-dump saves what the headset receives.\n");
            return 2;
        }
    }
    setvbuf(stdout, nullptr, _IONBF, 0);  // output may go to a file while other tools watch
    printf("gipvpad: elevated=%s\n", gip::IsElevated() ? "yes" : "no");

    // The DLL uses COM internally and fails with CO_E_NOTINITIALIZED without
    // this. COM is deliberately never uninitialized: the DLL keeps COM objects
    // alive after RemoveController, and process exit cleans up.
    HRESULT co = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    printf("CoInitializeEx(MTA)  -> %s\n", Hr(co).c_str());

    Synthetic s;
    if (!Load(s)) {
        printf("Cannot load xboxgipsynthetic.dll or its exports: %s\n", gip::ErrorText(GetLastError()).c_str());
        return 1;
    }

    if (audio) {
        if (dumpPath && _wfopen_s(&g_audioDump, dumpPath, L"wb") != 0) {
            printf("Cannot create %ls.\n", dumpPath);
            return 1;
        }
        int r = RunAudio(s, seconds);
        if (g_audioDump) fclose(g_audioDump);  // the headset is gone, so the callback no longer runs
        return r < 0 ? 1 : 0;
    }

    int totalFailed = 0;
    for (int c = 1; c <= cycles; ++c) {
        printf("--- cycle %d of %d\n", c, cycles);
        int failed = RunCycle(s, seconds);
        if (failed < 0) return 1;
        totalFailed += failed;
        if (c < cycles) Sleep(1500);
    }
    printf("All cycles done; exiting (%d failed reports).\n", totalFailed);
    return totalFailed ? 1 : 0;
}
