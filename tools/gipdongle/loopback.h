// SPDX-License-Identifier: GPL-3.0-only
//
// Sound for the controllers' headset jacks: records what Windows plays on one
// output device (WASAPI loopback, no administrator rights needed) and keeps
// it as 48 kHz stereo 16-bit, the format the jacks take.
//
// Loopback copies the sound; it does not move it. To give the controllers the
// sound alone, record a device that plays nowhere (a Voicemeeter input that
// no strip takes, say; AutomaticOutput finds one) and make it Windows' default
// output while they play: SetTakeOutput. The default it replaced comes back afterwards, and a marker
// file under %ProgramData% records the switch, so a crash cannot leave
// Windows playing into nothing: RestoreLeftoverOutput undoes it.
//
// To have the speakers play along, the recording is played on the replaced
// default device: SetSpeakers. The switch holds meanwhile, so turning that on
// or off moves no app's sound and the jacks never notice.
//
// Where the device has its own volume control (a USB DAC, Voicemeeter's
// inputs), the recording is taken before it, so the volume and mute are
// applied here. Where Windows does the volume in software (Steam's virtual
// device), the recording already has it. Both were checked by measuring. The
// mute is always applied here (mutegate.h).
//
// What waits between the recording and the jacks is in soundbuffer.h.
#pragma once

#include "../common/gip.h"
#include "mutegate.h"
#include "soundbuffer.h"

#include <objbase.h>
// The order matters: mmreg.h needs mmsystem.h, which WIN32_LEAN_AND_MEAN leaves out.
#include <mmsystem.h>
#include <mmreg.h>
#include <audioclient.h>
#include <endpointvolume.h>
#include <mmdeviceapi.h>
#include <tlhelp32.h>
#include <wrl/client.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <functional>
#include <initializer_list>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#pragma comment(lib, "ole32.lib")

namespace loopback {

using Microsoft::WRL::ComPtr;

struct OutputDevice {
    std::wstring id;
    std::string name;  // UTF-8
    bool isDefault = false;
};

inline std::string Utf8(const wchar_t* w) {
    int n = WideCharToMultiByte(CP_UTF8, 0, w, -1, nullptr, 0, nullptr, nullptr);
    std::string s(n > 0 ? size_t(n - 1) : 0, '\0');
    if (n > 1) WideCharToMultiByte(CP_UTF8, 0, w, -1, s.data(), n, nullptr, nullptr);
    return s;
}

// COM for one call on whatever thread makes it; undone only if this call did it.
struct ComScope {
    HRESULT hr = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    ~ComScope() {
        if (SUCCEEDED(hr)) CoUninitialize();
    }
};

inline std::string Clock() {
    SYSTEMTIME t;
    GetLocalTime(&t);
    char b[16];
    snprintf(b, sizeof b, "%02u:%02u:%02u.%03u", t.wHour, t.wMinute, t.wSecond, t.wMilliseconds);
    return b;
}

// PKEY_Device_FriendlyName, spelled out to avoid INITGUID.
inline const PROPERTYKEY& FriendlyNameKey() {
    static const PROPERTYKEY k = {{0xa45c254e, 0xdf1c, 0x4efd, {0x80, 0x20, 0x67, 0xd1, 0x46, 0xa8, 0x50, 0xe0}}, 14};
    return k;
}

inline std::string NameOf(IMMDevice* dev) {
    ComPtr<IPropertyStore> props;
    std::string name;
    if (SUCCEEDED(dev->OpenPropertyStore(STGM_READ, &props))) {
        PROPVARIANT pv;
        PropVariantInit(&pv);
        if (SUCCEEDED(props->GetValue(FriendlyNameKey(), &pv)) && pv.vt == VT_LPWSTR) name = Utf8(pv.pwszVal);
        PropVariantClear(&pv);
    }
    return name;
}

inline std::string NameOfId(IMMDeviceEnumerator* en, const std::wstring& id) {
    ComPtr<IMMDevice> dev;
    if (id.empty() || FAILED(en->GetDevice(id.c_str(), &dev))) return "(none)";
    return NameOf(dev.Get());
}

// Windows' default output device for `role`, or empty.
inline std::wstring DefaultOutputId(IMMDeviceEnumerator* en, ERole role) {
    ComPtr<IMMDevice> d;
    LPWSTR id = nullptr;
    std::wstring s;
    if (SUCCEEDED(en->GetDefaultAudioEndpoint(eRender, role, &d)) && SUCCEEDED(d->GetId(&id))) {
        s = id;
        CoTaskMemFree(id);
    }
    return s;
}

// The active output devices, the default one marked.
inline std::vector<OutputDevice> ListOutputDevices() {
    ComScope com;
    std::vector<OutputDevice> out;
    ComPtr<IMMDeviceEnumerator> en;
    if (FAILED(CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL, IID_PPV_ARGS(&en)))) return out;
    std::wstring def = DefaultOutputId(en.Get(), eConsole);
    ComPtr<IMMDeviceCollection> all;
    if (FAILED(en->EnumAudioEndpoints(eRender, DEVICE_STATE_ACTIVE, &all))) return out;
    UINT n = 0;
    all->GetCount(&n);
    for (UINT i = 0; i < n; ++i) {
        ComPtr<IMMDevice> dev;
        LPWSTR id = nullptr;
        if (FAILED(all->Item(i, &dev)) || FAILED(dev->GetId(&id))) continue;
        OutputDevice o;
        o.id = id;
        CoTaskMemFree(id);
        o.name = NameOf(dev.Get());
        o.isDefault = o.id == def;
        out.push_back(o);
    }
    return out;
}

// Whether a program of one of these file names is running (case ignored).
inline bool ProgramRunning(std::initializer_list<const wchar_t*> names) {
    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    if (snap == INVALID_HANDLE_VALUE) return false;
    PROCESSENTRY32W pe = {};
    pe.dwSize = sizeof pe;
    bool found = false;
    for (BOOL ok = Process32FirstW(snap, &pe); ok && !found; ok = Process32NextW(snap, &pe))
        for (const wchar_t* n : names)
            if (_wcsicmp(pe.szExeFile, n) == 0) found = true;
    CloseHandle(snap);
    return found;
}

// Whether a recording device whose name contains `part` is enabled and present.
inline bool RecordingDeviceActive(const char* part) {
    ComScope com;
    ComPtr<IMMDeviceEnumerator> en;
    ComPtr<IMMDeviceCollection> all;
    if (FAILED(CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL, IID_PPV_ARGS(&en))) ||
        FAILED(en->EnumAudioEndpoints(eCapture, DEVICE_STATE_ACTIVE, &all)))
        return false;
    UINT n = 0;
    all->GetCount(&n);
    for (UINT i = 0; i < n; ++i) {
        ComPtr<IMMDevice> dev;
        if (SUCCEEDED(all->Item(i, &dev)) && NameOf(dev.Get()).find(part) != std::string::npos) return true;
    }
    return false;
}

// The controllers' own output when none was picked: one that plays nowhere,
// so the user never has to work out which. The first of these that fits; the
// time is from an app handing Windows its sound to us getting it, with a
// 22 ms buffer in the app (measured on 2026-12-11).
// 1. Steam's virtual outputs, 30 ms. "Steam Streaming Speakers" feeds only
//    Remote Play. "Steam Streaming Microphone" feeds the virtual microphone
//    of that name, so it counts only while that microphone is disabled.
// 2. Voicemeeter VAIO3 Input, about 140 ms: its driver buffers much more.
//    (With a 128-sample stream open on it, some runs gave 90 ms and others
//    still 147, so that is not done.) Standard Voicemeeter and Banana have no
//    strip for it (Banana's two virtual strips take Voicemeeter Input and AUX
//    Input; a tone played to VAIO3 showed on none of its meters), and with
//    Voicemeeter closed nothing plays it. Potato gives it a strip, so not
//    while Potato runs.
// The id is empty when nothing fits; `why` says what was found either way.
inline OutputDevice AutomaticOutput(const std::vector<OutputDevice>& outs, std::string* why = nullptr) {
    auto find = [&outs](const char* part) -> const OutputDevice* {
        for (const auto& o : outs) {
            std::string name = o.name, want = part;
            for (auto* t : {&name, &want})
                for (auto& ch : *t) ch = char(tolower(static_cast<unsigned char>(ch)));
            if (name.find(want) != std::string::npos) return &o;
        }
        return nullptr;
    };
    std::string reason;
    OutputDevice pick;
    const OutputDevice* speakers = find("(Steam Streaming Speakers)");
    const OutputDevice* mic = find("(Steam Streaming Microphone)");
    const OutputDevice* vaio3 = find("Voicemeeter VAIO3 Input");
    if (speakers) {
        pick = *speakers;
        reason = "only Steam Remote Play listens to it, and it is quick";
    } else if (mic && !RecordingDeviceActive("(Steam Streaming Microphone)")) {
        pick = *mic;
        reason = "Steam's virtual microphone is off, so nothing listens to it, and it is quick";
    } else if (!vaio3) {
        reason = "no Voicemeeter VAIO3 Input (it comes with Voicemeeter)";
    } else if (ProgramRunning({L"voicemeeter8.exe", L"voicemeeter8x64.exe"})) {
        // Potato's file names, as scripts that start it use them; the
        // Banana package installed here holds voicemeeter(_x64).exe and
        // voicemeeterpro(_x64).exe.
        reason = "Voicemeeter Potato is running, and it plays Voicemeeter VAIO3 Input";
    } else {
        pick = *vaio3;
        reason = "no Voicemeeter strip takes it";
    }
    if (why) *why = reason;
    return pick;
}

namespace detail {

// Windows' own interface for choosing the default device, the one Sound
// settings uses. It is undocumented but has stayed the same from Windows 7 to
// 11; EarTrumpet and SoundSwitch rely on it too. Only SetDefaultEndpoint is
// called: the methods before it are declared to keep its place in the table.
struct __declspec(uuid("f8679f50-850a-41cf-9c72-430f290290c8")) IPolicyConfig : IUnknown {
    virtual HRESULT STDMETHODCALLTYPE GetMixFormat(PCWSTR, WAVEFORMATEX**) = 0;
    virtual HRESULT STDMETHODCALLTYPE GetDeviceFormat(PCWSTR, INT, WAVEFORMATEX**) = 0;
    virtual HRESULT STDMETHODCALLTYPE ResetDeviceFormat(PCWSTR) = 0;
    virtual HRESULT STDMETHODCALLTYPE SetDeviceFormat(PCWSTR, WAVEFORMATEX*, WAVEFORMATEX*) = 0;
    virtual HRESULT STDMETHODCALLTYPE GetProcessingPeriod(PCWSTR, INT, PINT64, PINT64) = 0;
    virtual HRESULT STDMETHODCALLTYPE SetProcessingPeriod(PCWSTR, PINT64) = 0;
    virtual HRESULT STDMETHODCALLTYPE GetShareMode(PCWSTR, void*) = 0;
    virtual HRESULT STDMETHODCALLTYPE SetShareMode(PCWSTR, void*) = 0;
    virtual HRESULT STDMETHODCALLTYPE GetPropertyValue(PCWSTR, const PROPERTYKEY&, PROPVARIANT*) = 0;
    virtual HRESULT STDMETHODCALLTYPE SetPropertyValue(PCWSTR, const PROPERTYKEY&, PROPVARIANT*) = 0;
    virtual HRESULT STDMETHODCALLTYPE SetDefaultEndpoint(PCWSTR id, ERole role) = 0;
    virtual HRESULT STDMETHODCALLTYPE SetEndpointVisibility(PCWSTR, INT) = 0;
};

// CPolicyConfigClient
constexpr CLSID kPolicyConfigClient = {0x870af99c, 0x171d, 0x4f9e, {0xaf, 0x0d, 0xe6, 0x3d, 0xf4, 0x0c, 0x2b, 0xc9}};

inline HRESULT SetDefault(const std::wstring& id, ERole role) {
    if (id.empty()) return E_INVALIDARG;
    ComPtr<IPolicyConfig> policy;
    HRESULT hr = CoCreateInstance(kPolicyConfigClient, nullptr, CLSCTX_ALL, __uuidof(IPolicyConfig), &policy);
    return SUCCEEDED(hr) ? policy->SetDefaultEndpoint(id.c_str(), role) : hr;
}

// The marker for a switch of the default output: our device, then the
// console and multimedia defaults it replaced, one ID a line.
inline std::wstring MarkerPath() {
    wchar_t base[MAX_PATH] = {};
    GetEnvironmentVariableW(L"ProgramData", base, MAX_PATH);
    std::wstring dir = std::wstring(base) + L"\\XboxControllerCustom";
    CreateDirectoryW(dir.c_str(), nullptr);
    return dir + L"\\headphones-output.txt";
}

inline void WriteMarker(const std::wstring& ours, const std::wstring& console, const std::wstring& media) {
    FILE* f = nullptr;
    if (_wfopen_s(&f, MarkerPath().c_str(), L"w, ccs=UTF-8") == 0 && f) {
        fwprintf(f, L"%ls\n%ls\n%ls\n", ours.c_str(), console.c_str(), media.c_str());
        fclose(f);
    }
}

// Gives the console and multimedia roles back to the devices that had them,
// if `ours` still has the console role (else the user chose since: leave it).
inline void GiveBack(IMMDeviceEnumerator* en, const std::wstring& ours, const std::wstring& console,
                     const std::wstring& media, const char* why) {
    std::wstring now = DefaultOutputId(en, eConsole);
    if (now != ours) {
        printf("  %s HEADPHONES: Windows' output was changed to %s meanwhile; left there\n", Clock().c_str(),
               NameOfId(en, now).c_str());
        return;
    }
    HRESULT hc = SetDefault(console, eConsole);
    if (DefaultOutputId(en, eMultimedia) == ours) SetDefault(media, eMultimedia);
    if (SUCCEEDED(hc))
        printf("  %s HEADPHONES: Windows' output back on %s%s\n", Clock().c_str(), NameOfId(en, console).c_str(), why);
    else
        printf("  %s HEADPHONES: could not switch Windows' output back to %s (0x%08lX); it stays on %s\n",
               Clock().c_str(), NameOfId(en, console).c_str(), static_cast<unsigned long>(hc),
               NameOfId(en, ours).c_str());
}

// The headsets' level, in the recorded device's Windows volume, and which
// device it was on: so another device, with another volume, starts where the
// last one left off rather than louder.
inline std::wstring LevelPath() {
    std::wstring p = MarkerPath();
    return p.substr(0, p.rfind(L'\\')) + L"\\headphones-level.txt";
}

inline bool LoadLevel(std::wstring* id, float* db) {
    FILE* f = nullptr;
    if (_wfopen_s(&f, LevelPath().c_str(), L"r, ccs=UTF-8") != 0 || !f) return false;
    wchar_t line[512] = {}, level[64] = {};
    bool ok = fgetws(line, 512, f) && fgetws(level, 64, f);
    fclose(f);
    if (!ok) return false;
    *id = line;
    while (!id->empty() && (id->back() == L'\n' || id->back() == L'\r')) id->pop_back();
    *db = float(_wtof(level));
    return *db > -97.0f && *db <= 0.0f && !id->empty();
}

inline void SaveLevel(const std::wstring& id, float db) {
    FILE* f = nullptr;
    if (_wfopen_s(&f, LevelPath().c_str(), L"w, ccs=UTF-8") != 0 || !f) return;
    fwprintf(f, L"%ls\n%.2f\n", id.c_str(), db);
    fclose(f);
}

}  // namespace detail

// A switch of the default output left behind by a run that did not end
// cleanly (the marker is still there): undo it. Call once when starting.
inline void RestoreLeftoverOutput() {
    FILE* f = nullptr;
    if (_wfopen_s(&f, detail::MarkerPath().c_str(), L"r, ccs=UTF-8") != 0 || !f) return;
    std::wstring line[3];
    wchar_t buf[512];
    for (auto& l : line) {
        if (!fgetws(buf, 511, f)) break;
        l = buf;
        while (!l.empty() && (l.back() == L'\n' || l.back() == L'\r')) l.pop_back();
    }
    fclose(f);
    ComScope com;
    ComPtr<IMMDeviceEnumerator> en;
    if (SUCCEEDED(CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL, IID_PPV_ARGS(&en))) &&
        !line[0].empty())
        detail::GiveBack(en.Get(), line[0], line[1], line[2], ", left switched by an earlier run");
    DeleteFileW(detail::MarkerPath().c_str());
}

// KSDATAFORMAT_SUBTYPE_IEEE_FLOAT and _PCM, spelled out to avoid ksmedia.h's INITGUID needs.
inline bool IsSubtype(const GUID& g, unsigned long first) {
    static const GUID base = {0x00000000, 0x0000, 0x0010, {0x80, 0x00, 0x00, 0xaa, 0x00, 0x38, 0x9b, 0x71}};
    return g.Data1 == first && g.Data2 == base.Data2 && g.Data3 == base.Data3 && !memcmp(g.Data4, base.Data4, 8);
}

enum class Samples { kUnsupported, kFloat32, kInt16, kInt24In32, kInt32 };

inline Samples SamplesOf(const WAVEFORMATEX* wf) {
    WORD tag = wf->wFormatTag;
    WORD valid = wf->wBitsPerSample;
    if (tag == WAVE_FORMAT_EXTENSIBLE) {
        const auto* x = reinterpret_cast<const WAVEFORMATEXTENSIBLE*>(wf);
        tag = IsSubtype(x->SubFormat, 3) ? WAVE_FORMAT_IEEE_FLOAT : IsSubtype(x->SubFormat, 1) ? WAVE_FORMAT_PCM : 0;
        valid = x->Samples.wValidBitsPerSample ? x->Samples.wValidBitsPerSample : wf->wBitsPerSample;
    }
    if (tag == WAVE_FORMAT_IEEE_FLOAT && wf->wBitsPerSample == 32) return Samples::kFloat32;
    if (tag == WAVE_FORMAT_PCM && wf->wBitsPerSample == 16) return Samples::kInt16;
    if (tag == WAVE_FORMAT_PCM && wf->wBitsPerSample == 32) return valid == 24 ? Samples::kInt24In32 : Samples::kInt32;
    return Samples::kUnsupported;
}

// Plays 48 kHz stereo on an output device, on a thread of its own, and moves
// that device's volume with another's: the speakers, while Windows' volume
// keys act on the device that is recorded for the headsets.
class SpeakerPlayer {
public:
    using Source = std::function<void(SoundBuffer::Reader&, float*, size_t)>;

    explicit SpeakerPlayer(Source source) : source_(std::move(source)) {}
    ~SpeakerPlayer() {
        stop_ = true;
        SetEvent(changed_);
        if (thread_.joinable()) thread_.join();
        CloseHandle(changed_);
    }

    // The device to play on; empty: none. Returns at once, so that whoever
    // calls it never waits for a device.
    void Play(const std::wstring& id) {
        {
            std::lock_guard<std::mutex> lock(mu_);
            if (id == wanted_) return;
            wanted_ = id;
        }
        if (!thread_.joinable()) thread_ = std::thread([this] { Run(); });
        SetEvent(changed_);
    }

    // The volume to move with, in dB; only changes to it count. NaN: unknown or muted.
    void Follow(float db) { leader_ = db; }

    // The device that plays, or empty.
    std::string Playing() {
        std::lock_guard<std::mutex> lock(mu_);
        return playing_;
    }

    // "20.1 ms of sound waits, 21 ms queued, 0 holes", or empty.
    std::string Report() {
        std::lock_guard<std::mutex> lock(mu_);
        if (playing_.empty()) return {};
        char b[96];
        snprintf(b, sizeof b, "%.1f ms of sound waits, %.0f ms queued, %d holes", waitMs_, queuedMs_, holes_);
        return b;
    }

private:
    std::wstring Wanted() {
        std::lock_guard<std::mutex> lock(mu_);
        return wanted_;
    }
    void SetPlaying(const std::string& name) {
        std::lock_guard<std::mutex> lock(mu_);
        playing_ = name;
    }

    void Run() {
        ComScope com;
        SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_TIME_CRITICAL);  // ahead of games' threads
        std::string said;
        while (!stop_) {
            const std::wstring id = Wanted();
            if (!id.empty()) {
                const std::string problem = PlayOn(id);
                if (!problem.empty() && problem != said)
                    printf("  %s HEADPHONES: %s\n", Clock().c_str(), problem.c_str());
                said = problem;
                if (stop_ || Wanted() != id) continue;
            }
            WaitForSingleObject(changed_, id.empty() ? INFINITE : 1000);  // a device that failed: again in a second
        }
    }

    // Plays until something else is wanted; returns what went wrong, if anything.
    std::string PlayOn(const std::wstring& id) {
        ComPtr<IMMDeviceEnumerator> en;
        ComPtr<IMMDevice> dev;
        ComPtr<IAudioClient> client;
        ComPtr<IAudioRenderClient> render;
        ComPtr<IAudioEndpointVolume> vol;
        UINT32 size = 0;
        WAVEFORMATEX wf = {WAVE_FORMAT_IEEE_FLOAT, 2, SoundBuffer::kOutRate, SoundBuffer::kOutRate * 8, 8, 32, 0};
        struct Event {
            HANDLE h = CreateEventW(nullptr, FALSE, FALSE, nullptr);
            ~Event() { CloseHandle(h); }
        } ready;
        HRESULT hr = CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL, IID_PPV_ARGS(&en));
        if (SUCCEEDED(hr)) hr = en->GetDevice(id.c_str(), &dev);
        if (FAILED(hr)) return "the speakers are not available";
        const std::string name = NameOf(dev.Get());
        hr = dev->Activate(__uuidof(IAudioClient), CLSCTX_ALL, nullptr, &client);
        if (SUCCEEDED(hr))  // Windows converts to the device's own format
            hr = client->Initialize(AUDCLNT_SHAREMODE_SHARED,
                                    AUDCLNT_STREAMFLAGS_EVENTCALLBACK | AUDCLNT_STREAMFLAGS_AUTOCONVERTPCM |
                                        AUDCLNT_STREAMFLAGS_SRC_DEFAULT_QUALITY,
                                    0, 0, &wf, nullptr);
        if (SUCCEEDED(hr)) hr = client->SetEventHandle(ready.h);
        if (SUCCEEDED(hr)) hr = client->GetBufferSize(&size);
        if (SUCCEEDED(hr)) hr = client->GetService(IID_PPV_ARGS(&render));
        BYTE* p = nullptr;
        if (SUCCEEDED(hr)) hr = render->GetBuffer(size, &p);  // starts with silence
        if (SUCCEEDED(hr)) hr = render->ReleaseBuffer(size, AUDCLNT_BUFFERFLAGS_SILENT);
        if (SUCCEEDED(hr)) hr = client->Start();
        if (FAILED(hr)) return Failed("cannot play on " + name, hr);
        dev->Activate(__uuidof(IAudioEndpointVolume), CLSCTX_ALL, nullptr, &vol);
        SetPlaying(name);
        printf("  %s HEADPHONES: the speakers play too: %s\n", Clock().c_str(), name.c_str());

        SoundBuffer::Reader reader;
        Link link;
        constexpr UINT32 kFade = 240;  // out over 5 ms, so that stopping doesn't click
        UINT32 fade = kFade;           // frames of it left
        bool leaving = false;
        while (fade) {
            if (WaitForSingleObject(ready.h, 100) == WAIT_TIMEOUT && leaving) break;
            leaving = leaving || stop_ || Wanted() != id;
            UINT32 queued = 0;
            if (FAILED(hr = client->GetCurrentPadding(&queued))) break;
            const UINT32 n = size - queued;
            if (n) {
                if (FAILED(hr = render->GetBuffer(n, &p))) break;
                float* out = reinterpret_cast<float*>(p);
                source_(reader, out, n);
                for (UINT32 i = 0; leaving && i < n; ++i) {
                    if (fade) --fade;
                    out[i * 2] *= float(fade) / kFade;
                    out[i * 2 + 1] *= float(fade) / kFade;
                }
                if (FAILED(hr = render->ReleaseBuffer(n, 0))) break;
            }
            if (vol) link.Update(vol.Get(), leader_);
            std::lock_guard<std::mutex> lock(mu_);
            waitMs_ = reader.waitMs;
            queuedMs_ = queued * 1000.0 / SoundBuffer::kOutRate;
            holes_ = reader.holes;
        }
        if (SUCCEEDED(hr)) Sleep(size * 1000 / SoundBuffer::kOutRate + 10);  // until the fade has played
        client->Stop();
        SetPlaying("");
        if (FAILED(hr)) return Failed(name + " stopped playing", hr);
        printf("  %s HEADPHONES: the speakers stopped\n", Clock().c_str());
        return {};
    }

    static std::string Failed(const std::string& what, HRESULT hr) {
        char b[32];
        snprintf(b, sizeof b, " (0x%08lX)", static_cast<unsigned long>(hr));
        return what + b;
    }

    // Keeps the speakers' volume as far above or below the leader's as it was
    // when they started, or as the user last put it.
    struct Link {
        float offset = 0, leader = 0, set = 0;
        bool on = false;

        void Update(IAudioEndpointVolume* vol, float now) {
            float own = 0;
            if (std::isnan(now) || FAILED(vol->GetMasterVolumeLevel(&own))) return;
            if (!on || std::fabs(own - set) > 0.1f) {  // first, or the user moved the speakers' own
                offset = own - (on ? leader : now);
                set = own;
            }
            if (on && std::fabs(now - leader) > 0.01f) {
                // Always from the offset, never step by step: at the end of the
                // speakers' range steps would be lost, and they would come back louder.
                float lo = 0, hi = 0, step = 0;
                if (FAILED(vol->GetVolumeRange(&lo, &hi, &step))) return;
                if (SUCCEEDED(vol->SetMasterVolumeLevel(std::clamp(now + offset, lo, hi), nullptr)))
                    vol->GetMasterVolumeLevel(&set);
            }
            leader = now;
            on = true;
        }
    };

    Source source_;
    std::thread thread_;
    HANDLE changed_ = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    std::atomic<bool> stop_{false};
    std::atomic<float> leader_{std::nanf("")};
    std::mutex mu_;  // for the rest
    std::wstring wanted_;
    std::string playing_;
    double waitMs_ = 0, queuedMs_ = 0;
    int holes_ = 0;
};

// Records an output device while any jack plays, on a thread of its own, at
// the device's rate. Each jack reads it at its own pace, as 48 kHz stereo
// (soundbuffer.h). It can also make that device Windows' default meanwhile.
class Capture {
public:
    ~Capture() { Stop(); }

    // `deviceId` empty: Windows' default output device, followed when it changes.
    void Start(const std::wstring& deviceId) {
        Stop();
        stop_ = false;
        deviceId_ = deviceId;
        thread_ = std::thread([this] { Run(); });
    }

    void Stop() {
        stop_ = true;
        if (thread_.joinable()) thread_.join();
        std::lock_guard<std::mutex> lock(mu_);
        buffer_.Reset(buffer_.Rate());
        plain_.Reset(plain_.Rate());
    }

    // `frames` frames of 48 kHz stereo, interleaved, for the jack `r` reads
    // for; each jack reads at its own pace.
    void Read(SoundBuffer::Reader& r, int16_t* out, size_t frames) {
        std::lock_guard<std::mutex> lock(mu_);
        float tmp[1024];
        while (frames) {
            size_t n = std::min<size_t>(frames, 512);
            buffer_.Read(r, tmp, n);
            for (size_t i = 0; i < n * 2; ++i)
                out[i] = int16_t(std::lround(std::clamp(tmp[i], -1.0f, 1.0f) * 32767.0f));
            out += n * 2;
            frames -= n;
        }
    }

    // How often Windows said that sound was missing from the recording.
    unsigned Gaps() const { return gaps_; }

    // What is being recorded, or why nothing is.
    std::string Describe() {
        std::lock_guard<std::mutex> lock(mu_);
        return describe_;
    }

    // The recorded device's volume, as the headsets get it: "-11.0 dB",
    // "muted", or "unknown".
    std::string VolumeText() const {
        float db = volumeDb_.load();
        if (std::isnan(db)) return "unknown";
        if (db <= kMutedDb) return "muted";
        char b[24];
        snprintf(b, sizeof b, "%.1f dB", db);
        return b;
    }

    // While `on`, the recorded device (a fixed one, not the default) is
    // Windows' default output, for the console and multimedia roles; the
    // communications role is left alone. Applied on the recording thread.
    void SetTakeOutput(bool on) { wantOutput_ = on; }

    // Whether the device that SetTakeOutput replaced plays the recording too,
    // at its own volume.
    void SetSpeakers(bool on) { wantSpeakers_ = on; }
    std::string SpeakersPlaying() { return speakers_.Playing(); }
    std::string SpeakersReport() { return speakers_.Report(); }

    // Whether any jack plays or is about to. Only then does it record: an open
    // sound stream keeps the PC from going to sleep.
    void SetPlaying(bool on) { playing_ = on; }
    bool TookOutput() const { return tookOutput_.load(); }

private:
    static constexpr float kMutedDb = -1000.0f;

    // Brings Windows' default output in line with SetTakeOutput, acting on
    // changes only: the user may pick another device while the controllers
    // play, and that choice stands. The default it replaced comes back
    // afterwards, unless the user picked another one meanwhile.
    void ApplyOutput(IMMDeviceEnumerator* en, const std::wstring& ours, const std::string& name,
                     IAudioEndpointVolume* vol, bool want) {
        if (want == appliedOutput_ || deviceId_.empty()) return;
        appliedOutput_ = want;
        if (!want) {
            if (!tookOutput_) return;
            tookOutput_ = false;
            KeepLevel(ours, true);
            detail::GiveBack(en, ours, prevConsole_, prevMedia_, "");
            DeleteFileW(detail::MarkerPath().c_str());
            return;
        }
        CarryLevel(en, ours, name, vol);
        std::wstring console = DefaultOutputId(en, eConsole), media = DefaultOutputId(en, eMultimedia);
        if (console == ours && media == ours) return;  // already the default: nothing to give back
        detail::WriteMarker(ours, console, media);
        HRESULT hr = detail::SetDefault(ours, eConsole);
        if (SUCCEEDED(hr)) hr = detail::SetDefault(ours, eMultimedia);
        if (FAILED(hr)) {
            printf("  %s HEADPHONES: could not make %s Windows' output (0x%08lX)\n", Clock().c_str(), name.c_str(),
                   static_cast<unsigned long>(hr));
            detail::SetDefault(console, eConsole);
            detail::SetDefault(media, eMultimedia);
            DeleteFileW(detail::MarkerPath().c_str());
            return;
        }
        prevConsole_ = console;
        prevMedia_ = media;
        tookOutput_ = true;
        printf("  %s HEADPHONES: Windows' output is %s while the controllers play (was %s)\n", Clock().c_str(),
               name.c_str(), NameOfId(en, console).c_str());
    }

    // Before the headsets play through `ours`: if they last played through
    // another device, its level comes along. The first time, VAIO3's level
    // does, as it was their device before Steam's, or else -18 dB (30 %),
    // which is quiet but clear.
    void CarryLevel(IMMDeviceEnumerator* en, const std::wstring& ours, const std::string& name,
                    IAudioEndpointVolume* vol) {
        if (!vol) return;
        std::wstring lastId;
        float db = -18.0f, lo = -96.0f, hi = 0, inc = 0;
        const char* from = "a quiet start";
        if (detail::LoadLevel(&lastId, &db)) {
            if (lastId == ours) return;  // the same device: its volume is the level
            from = "the headsets' last level";
        } else {
            for (const auto& o : ListOutputDevices())
                if (o.name.find("Voicemeeter VAIO3 Input") == 0) {
                    if (o.id == ours) return;  // it is this device: leave it as the user had it
                    ComPtr<IMMDevice> dev;
                    ComPtr<IAudioEndpointVolume> v;
                    if (SUCCEEDED(en->GetDevice(o.id.c_str(), &dev)) &&
                        SUCCEEDED(dev->Activate(__uuidof(IAudioEndpointVolume), CLSCTX_ALL, nullptr, &v)) &&
                        SUCCEEDED(v->GetMasterVolumeLevel(&db)))
                        from = "Voicemeeter VAIO3 Input's level";
                }
        }
        vol->GetVolumeRange(&lo, &hi, &inc);
        db = std::clamp(db, lo, hi);
        if (SUCCEEDED(vol->SetMasterVolumeLevel(db, nullptr)))
            printf("  %s HEADPHONES: %s's volume set to %.1f dB (%s)\n", Clock().c_str(), name.c_str(), db, from);
    }

    // Remembers the level the headsets play at, once it has held for 2 s.
    void KeepLevel(const std::wstring& ours, bool now = false) {
        const float db = volumeDb_.load();
        if (std::isnan(db) || db <= kMutedDb) return;
        const ULONGLONG t = GetTickCount64();
        if (db != levelSeen_) {
            levelSeen_ = db;
            levelSince_ = t;
        }
        if (levelSeen_ != levelSaved_ && (now || t >= levelSince_ + 2000)) {
            detail::SaveLevel(ours, levelSeen_);
            levelSaved_ = levelSeen_;
        }
    }

    void SetDescribe(const std::string& s) {
        bool changed;
        {
            std::lock_guard<std::mutex> lock(mu_);
            changed = describe_ != s;
            describe_ = s;
        }
        if (changed) printf("  %s HEADPHONES: %s\n", Clock().c_str(), s.c_str());
    }

    // Records until stopped; if the device goes away (or, for the default
    // device, Windows switches to another), opens it again after a second.
    void Run() {
        ComScope com;
        SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_TIME_CRITICAL);  // ahead of games' threads
        while (!stop_) {
            RecordOnce();
            for (int i = 0; i < 20 && !stop_; ++i) Sleep(50);
        }
    }

    // A silent stream of our own on the recorded device. Without any stream
    // playing, Windows stops the device and the recording with it, and the
    // jacks' buffers would empty and refill at every pause. Its 200 ms are
    // topped up every time the recorder wakes; a gap in silence is silence.
    struct Silence {
        ComPtr<IAudioClient> client;
        ComPtr<IAudioRenderClient> render;
        UINT32 frames = 0;

        void Open(IMMDevice* dev, const WAVEFORMATEX* wf) {
            if (FAILED(dev->Activate(__uuidof(IAudioClient), CLSCTX_ALL, nullptr, &client)) ||
                FAILED(client->Initialize(AUDCLNT_SHAREMODE_SHARED, 0, 2000000, 0, wf, nullptr)) ||
                FAILED(client->GetBufferSize(&frames)) || FAILED(client->GetService(IID_PPV_ARGS(&render)))) {
                client.Reset();
                return;
            }
        }
        void Start() {
            if (!client) return;
            Fill();
            client->Start();
        }
        void Stop() {
            if (!client) return;
            client->Stop();
            client->Reset();
        }
        void Fill() {
            UINT32 pad = 0;
            BYTE* p = nullptr;
            if (client && SUCCEEDED(client->GetCurrentPadding(&pad)) && pad < frames &&
                SUCCEEDED(render->GetBuffer(frames - pad, &p)))
                render->ReleaseBuffer(frames - pad, AUDCLNT_BUFFERFLAGS_SILENT);
        }
        ~Silence() {
            if (client) client->Stop();
        }
    };

    void RecordOnce() {
        ComPtr<IMMDeviceEnumerator> en;
        ComPtr<IMMDevice> dev;
        HRESULT hr = CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL, IID_PPV_ARGS(&en));
        if (SUCCEEDED(hr))
            hr = deviceId_.empty() ? en->GetDefaultAudioEndpoint(eRender, eConsole, &dev)
                                   : en->GetDevice(deviceId_.c_str(), &dev);
        if (FAILED(hr)) {
            SetDescribe(deviceId_.empty() ? "no default output device" : "the chosen output device is not available");
            return;
        }
        std::string name = NameOf(dev.Get());
        LPWSTR idNow = nullptr;
        std::wstring openedId;
        if (SUCCEEDED(dev->GetId(&idNow))) {
            openedId = idNow;
            CoTaskMemFree(idNow);
        }
        ComPtr<IAudioClient> client;
        WAVEFORMATEX* wf = nullptr;
        hr = dev->Activate(__uuidof(IAudioClient), CLSCTX_ALL, nullptr, &client);
        if (SUCCEEDED(hr)) hr = client->GetMixFormat(&wf);
        if (FAILED(hr)) {
            SetDescribe("cannot open " + name);
            return;
        }
        const Samples kind = SamplesOf(wf);
        const unsigned rate = wf->nSamplesPerSec, channels = wf->nChannels;
        if (kind == Samples::kUnsupported || !channels || !rate) {
            CoTaskMemFree(wf);
            SetDescribe(name + ": its sample format is not supported");
            return;
        }
        Silence silence;
        silence.Open(dev.Get(), wf);
        struct Event {
            HANDLE h = CreateEventW(nullptr, FALSE, FALSE, nullptr);
            ~Event() { CloseHandle(h); }
        } ready;
        hr = client->Initialize(AUDCLNT_SHAREMODE_SHARED, AUDCLNT_STREAMFLAGS_LOOPBACK | AUDCLNT_STREAMFLAGS_EVENTCALLBACK,
                                0, 0, wf, nullptr);
        CoTaskMemFree(wf);
        if (SUCCEEDED(hr)) hr = client->SetEventHandle(ready.h);
        ComPtr<IAudioCaptureClient> cap;
        if (SUCCEEDED(hr)) hr = client->GetService(IID_PPV_ARGS(&cap));
        if (FAILED(hr)) {
            char b[32];
            snprintf(b, sizeof b, " (0x%08lX)", static_cast<unsigned long>(hr));
            SetDescribe("cannot record " + name + b);
            return;
        }
        {
            std::lock_guard<std::mutex> lock(mu_);
            buffer_.Reset(rate);
            plain_.Reset(rate);
        }
        ComPtr<IAudioEndpointVolume> vol;
        DWORD hardware = 0;
        if (SUCCEEDED(dev->Activate(__uuidof(IAudioEndpointVolume), CLSCTX_ALL, nullptr, &vol)))
            vol->QueryHardwareSupport(&hardware);
        char fmt[64];
        snprintf(fmt, sizeof fmt, " (%u Hz, %u ch)", rate, channels);
        SetDescribe("recording " + name + fmt);
        appliedOutput_ = false;

        // The device's volume, followed every 50 ms and eased in over ~5 ms
        // so a change does not click; only where the recording lacks it.
        // plainGain takes the volume out again where the recording has it, for
        // the speakers, which have their own.
        float gain = -1, target = 1, plainGain = 1, plainTarget = 1;
        const float ease = float(1.0 - std::exp(-1.0 / (rate * 0.005)));
        ULONGLONG nextVolume = 0;
        auto readVolume = [&] {
            BOOL muted = FALSE;
            float db = 0;
            if (vol && SUCCEEDED(vol->GetMute(&muted)) && SUCCEEDED(vol->GetMasterVolumeLevel(&db))) {
                target = (hardware & ENDPOINT_HARDWARE_SUPPORT_VOLUME) ? float(std::pow(10.0, db / 20.0)) : 1.0f;
                volumeDb_ = muted ? kMutedDb : db;
                plainTarget = (hardware & ENDPOINT_HARDWARE_SUPPORT_VOLUME)
                                  ? 1.0f
                                  : float(std::pow(10.0, std::min(-db, 60.0f) / 20.0));
                speakers_.Follow(muted ? std::nanf("") : db);
            } else {
                target = plainTarget = 1;
                volumeDb_ = std::nanf("");
                speakers_.Follow(std::nanf(""));
            }
            if (gain < 0) {
                gain = target;
                plainGain = plainTarget;
            }
            if (tookOutput_) KeepLevel(openedId);
        };

        // The mute, for the jacks and for the speakers: read for every packet,
        // as 50 ms of a muted device's sound could be painfully loud.
        MuteGate gate(rate), plainGate(rate);
        std::vector<float> in, plain;
        ULONGLONG nextCheck = GetTickCount64() + 1000;
        bool recording = false, first = true;
        while (!stop_) {
            if (playing_ != recording) {
                recording = !recording;
                if (recording) {
                    first = true;
                    {
                        std::lock_guard<std::mutex> lock(mu_);
                        buffer_.Reset(rate);  // nothing from last time
                        plain_.Reset(rate);
                    }
                    silence.Start();
                    if (FAILED(hr = client->Start())) break;
                } else {
                    client->Stop();
                    client->Reset();
                    silence.Stop();
                }
            }
            WaitForSingleObject(ready.h, 20);
            if (GetTickCount64() >= nextVolume) {
                nextVolume = GetTickCount64() + (wantSpeakers_ ? 10 : 50);  // both volumes move together
                readVolume();
            }
            if (recording) silence.Fill();
            UINT32 next = 0;
            while (SUCCEEDED(hr = cap->GetNextPacketSize(&next)) && next) {
                BYTE* data = nullptr;
                UINT32 frames = 0;
                DWORD flags = 0;
                if (FAILED(hr = cap->GetBuffer(&data, &frames, &flags, nullptr, nullptr))) break;
                if ((flags & AUDCLNT_BUFFERFLAGS_DATA_DISCONTINUITY) && !first) ++gaps_;  // undefined on the first
                first = false;
                in.resize(size_t(frames) * 2);
                plain.resize(size_t(frames) * 2);
                for (UINT32 f = 0; f < frames; ++f) {
                    gain += (target - gain) * ease;
                    plainGain += (plainTarget - plainGain) * ease;
                    float l = 0, r = 0;
                    if (!(flags & AUDCLNT_BUFFERFLAGS_SILENT)) {
                        l = SampleAt(data, kind, size_t(f) * channels);
                        r = channels > 1 ? SampleAt(data, kind, size_t(f) * channels + 1) : l;
                    }
                    in[f * 2] = l * gain;
                    in[f * 2 + 1] = r * gain;
                    plain[f * 2] = l * plainGain;
                    plain[f * 2 + 1] = r * plainGain;
                }
                cap->ReleaseBuffer(frames);
                BOOL muted = FALSE;
                if (vol && SUCCEEDED(vol->GetMute(&muted))) {  // else: as it was
                    gate.Set(muted != FALSE);
                    plainGate.Set(muted != FALSE);
                }
                gate.Apply(in.data(), frames);
                plainGate.Apply(plain.data(), frames);
                std::lock_guard<std::mutex> lock(mu_);
                buffer_.Write(in.data(), frames);
                plain_.Write(plain.data(), frames);
            }
            if (FAILED(hr)) break;  // e.g. AUDCLNT_E_DEVICE_INVALIDATED: open it again
            ApplyOutput(en.Get(), openedId, name, vol.Get(), wantOutput_.load());
            const bool speakers = wantSpeakers_ && tookOutput_ && prevConsole_ != openedId;
            if (speakers != speakersOn_) {
                if (speakers) readVolume();  // ApplyOutput may just have set it, and they start from here
                speakersOn_ = speakers;
                speakers_.Play(speakers ? prevConsole_ : std::wstring());
            }
            if (deviceId_.empty() && GetTickCount64() >= nextCheck) {  // follow the default device
                nextCheck = GetTickCount64() + 1000;
                if (DefaultOutputId(en.Get(), eConsole) != openedId) break;
            }
        }
        client->Stop();
        speakersOn_ = false;
        speakers_.Play({});
        ApplyOutput(en.Get(), openedId, name, vol.Get(), false);  // leaving this device: give the default back
        if (FAILED(hr) && !stop_) SetDescribe(name + " went away; trying again");
    }

    static float SampleAt(const BYTE* data, Samples kind, size_t i) {
        switch (kind) {
        case Samples::kFloat32: return reinterpret_cast<const float*>(data)[i];
        case Samples::kInt16: return reinterpret_cast<const int16_t*>(data)[i] / 32768.0f;
        case Samples::kInt24In32:
        case Samples::kInt32: return float(reinterpret_cast<const int32_t*>(data)[i] / 2147483648.0);
        default: return 0;
        }
    }

    std::thread thread_;
    std::atomic<bool> stop_{true};
    std::wstring deviceId_;
    std::mutex mu_;
    SoundBuffer buffer_, plain_;  // under mu_: for the jacks, and before the volume for the speakers
    std::string describe_ = "not started";
    std::atomic<float> volumeDb_{std::nanf("")};
    std::atomic<unsigned> gaps_{0};
    std::atomic<bool> wantOutput_{false}, tookOutput_{false}, playing_{false};
    bool appliedOutput_ = false;
    std::wstring prevConsole_, prevMedia_;  // the defaults the switch replaced
    float levelSeen_ = kMutedDb, levelSaved_ = kMutedDb;
    ULONGLONG levelSince_ = 0;
    std::atomic<bool> wantSpeakers_{false};
    bool speakersOn_ = false;
    SpeakerPlayer speakers_{[this](SoundBuffer::Reader& r, float* out, size_t frames) {  // last: it reads the rest
        std::lock_guard<std::mutex> lock(mu_);
        plain_.Read(r, out, frames);
    }};
};

}  // namespace loopback
