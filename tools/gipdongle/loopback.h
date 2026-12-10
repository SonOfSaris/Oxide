// SPDX-License-Identifier: GPL-2.0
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
// The recording is taken before the device's volume and mute (checked on a
// USB DAC and on Voicemeeter's inputs, which report hardware volume), so the
// device's volume and mute are applied here, to what Read gives.
#pragma once

#include "../common/gip.h"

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
#include <initializer_list>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#pragma comment(lib, "ole32.lib")

namespace loopback {

using Microsoft::WRL::ComPtr;

constexpr unsigned kRate = 48000;  // what Read delivers: 48 kHz stereo 16-bit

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

// The controllers' own output when none was picked: one that plays nowhere,
// so the user never has to work out which. That is Voicemeeter VAIO3 Input:
// standard Voicemeeter and Banana have no strip for it (Banana's two virtual
// strips take Voicemeeter Input and AUX Input; a tone played to VAIO3 showed
// on none of its meters), and with Voicemeeter closed nothing plays it.
// Potato gives it a strip of its own, so with Potato running nothing fits.
// The id is empty when nothing fits; `why` says what was found either way.
inline OutputDevice AutomaticOutput(const std::vector<OutputDevice>& outs, std::string* why = nullptr) {
    static const char kVaio3[] = "Voicemeeter VAIO3 Input";
    const OutputDevice* vaio3 = nullptr;
    for (const auto& o : outs)
        if (_strnicmp(o.name.c_str(), kVaio3, sizeof kVaio3 - 1) == 0) vaio3 = &o;
    std::string reason;
    OutputDevice pick;
    if (!vaio3) {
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

// Records one output device on its own thread. Read() takes 48 kHz stereo
// from a buffer kept between kTargetMs and kMaxMs: more (the device's clock
// runs faster than ours) and the oldest sound is dropped; empty (nothing
// plays, or the device's clock runs slower) and Read() gives silence until
// kTargetMs has built up again.
class Capture {
public:
    static constexpr unsigned kTargetMs = 40, kMaxMs = 120;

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
        ring_.clear();
        filling_ = true;
    }

    // `frames` frames of 48 kHz stereo, interleaved.
    void Read(int16_t* out, size_t frames) {
        std::lock_guard<std::mutex> lock(mu_);
        size_t want = frames * 2;
        if (filling_ && ring_.size() >= size_t(kRate) * 2 * kTargetMs / 1000) filling_ = false;
        if (filling_ || ring_.size() < want) {
            if (!filling_) ++underflows_;
            filling_ = true;
            std::fill(out, out + want, int16_t(0));
            return;
        }
        std::copy(ring_.begin(), ring_.begin() + ptrdiff_t(want), out);
        ring_.erase(ring_.begin(), ring_.begin() + ptrdiff_t(want));
    }

    // Drops what was recorded while nobody listened, so the next Read starts
    // fresh rather than with old sound.
    void Discard() {
        std::lock_guard<std::mutex> lock(mu_);
        ring_.clear();
        filling_ = true;
    }

    // What is being recorded, or why nothing is.
    std::string Describe() {
        std::lock_guard<std::mutex> lock(mu_);
        return describe_;
    }

    int Underflows() const { return underflows_.load(); }
    int Overflows() const { return overflows_.load(); }

    // The recorded device's volume as applied to Read's sound: "-11.0 dB",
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
    bool TookOutput() const { return tookOutput_.load(); }

private:
    static constexpr float kMutedDb = -1000.0f;

    // Brings Windows' default output in line with SetTakeOutput, acting on
    // changes only: the user may pick another device while the controllers
    // play, and that choice stands. The default it replaced comes back
    // afterwards, unless the user picked another one meanwhile.
    void ApplyOutput(IMMDeviceEnumerator* en, const std::wstring& ours, const std::string& name, bool want) {
        if (want == appliedOutput_ || deviceId_.empty()) return;
        appliedOutput_ = want;
        if (!want) {
            if (!tookOutput_) return;
            tookOutput_ = false;
            detail::GiveBack(en, ours, prevConsole_, prevMedia_, "");
            DeleteFileW(detail::MarkerPath().c_str());
            return;
        }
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
        while (!stop_) {
            RecordOnce();
            for (int i = 0; i < 20 && !stop_; ++i) Sleep(50);
        }
    }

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
        hr = client->Initialize(AUDCLNT_SHAREMODE_SHARED, AUDCLNT_STREAMFLAGS_LOOPBACK, 1000000 /* 100 ms */, 0, wf,
                                nullptr);
        CoTaskMemFree(wf);
        ComPtr<IAudioCaptureClient> cap;
        if (SUCCEEDED(hr)) hr = client->GetService(IID_PPV_ARGS(&cap));
        if (SUCCEEDED(hr)) hr = client->Start();
        if (FAILED(hr)) {
            char b[32];
            snprintf(b, sizeof b, " (0x%08lX)", static_cast<unsigned long>(hr));
            SetDescribe("cannot record " + name + b);
            return;
        }
        char fmt[64];
        snprintf(fmt, sizeof fmt, " (%u Hz, %u ch)", rate, channels);
        SetDescribe("recording " + name + fmt);
        ComPtr<IAudioEndpointVolume> vol;
        dev->Activate(__uuidof(IAudioEndpointVolume), CLSCTX_ALL, nullptr, &vol);
        appliedOutput_ = false;

        // The device's volume, followed every 50 ms and eased in over ~5 ms
        // so a change does not click.
        float gain = -1, target = 1;
        const float ease = float(1.0 - std::exp(-1.0 / (rate * 0.005)));
        ULONGLONG nextVolume = 0;
        auto readVolume = [&] {
            BOOL muted = FALSE;
            float db = 0;
            if (vol && SUCCEEDED(vol->GetMute(&muted)) && SUCCEEDED(vol->GetMasterVolumeLevel(&db))) {
                target = muted ? 0.0f : float(std::pow(10.0, db / 20.0));
                volumeDb_ = muted ? kMutedDb : db;
            } else {
                target = 1;
                volumeDb_ = std::nanf("");
            }
            if (gain < 0) gain = target;
        };

        // Linear resampling to 48 kHz: `pos` is where the next output sample
        // falls, in input samples after `prev`.
        double step = double(rate) / kRate, pos = 0;
        float prev[2] = {0, 0};
        std::vector<int16_t> out;
        ULONGLONG nextCheck = GetTickCount64() + 1000;
        while (!stop_) {
            if (GetTickCount64() >= nextVolume) {
                nextVolume = GetTickCount64() + 50;
                readVolume();
            }
            UINT32 next = 0;
            while (SUCCEEDED(hr = cap->GetNextPacketSize(&next)) && next) {
                BYTE* data = nullptr;
                UINT32 frames = 0;
                DWORD flags = 0;
                if (FAILED(hr = cap->GetBuffer(&data, &frames, &flags, nullptr, nullptr))) break;
                out.clear();
                for (UINT32 f = 0; f < frames; ++f) {
                    float cur[2];
                    gain += (target - gain) * ease;
                    if (flags & AUDCLNT_BUFFERFLAGS_SILENT) {
                        cur[0] = cur[1] = 0;
                    } else {
                        cur[0] = SampleAt(data, kind, size_t(f) * channels) * gain;
                        cur[1] = channels > 1 ? SampleAt(data, kind, size_t(f) * channels + 1) * gain : cur[0];
                    }
                    // Output samples between prev (pos 0) and cur (pos 1).
                    while (pos <= 1.0) {
                        for (int c = 0; c < 2; ++c) {
                            float v = prev[c] + float(pos) * (cur[c] - prev[c]);
                            out.push_back(int16_t(std::lround(std::clamp(v, -1.0f, 1.0f) * 32767.0f)));
                        }
                        pos += step;
                    }
                    pos -= 1.0;
                    prev[0] = cur[0];
                    prev[1] = cur[1];
                }
                cap->ReleaseBuffer(frames);
                Push(out);
            }
            if (FAILED(hr)) break;  // e.g. AUDCLNT_E_DEVICE_INVALIDATED: open it again
            ApplyOutput(en.Get(), openedId, name, wantOutput_.load());
            if (deviceId_.empty() && GetTickCount64() >= nextCheck) {  // follow the default device
                nextCheck = GetTickCount64() + 1000;
                if (DefaultOutputId(en.Get(), eConsole) != openedId) break;
            }
            Sleep(4);
        }
        client->Stop();
        ApplyOutput(en.Get(), openedId, name, false);  // leaving this device: give the default back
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

    void Push(const std::vector<int16_t>& s) {
        std::lock_guard<std::mutex> lock(mu_);
        ring_.insert(ring_.end(), s.begin(), s.end());
        size_t max = size_t(kRate) * 2 * kMaxMs / 1000;
        if (ring_.size() > max && !filling_) {  // our clock is behind the device's: drop back to the target
            size_t keep = size_t(kRate) * 2 * kTargetMs / 1000;
            ring_.erase(ring_.begin(), ring_.end() - ptrdiff_t(keep));
            ++overflows_;
        } else if (ring_.size() > max) {  // nobody is reading yet: keep only the newest
            ring_.erase(ring_.begin(), ring_.end() - ptrdiff_t(size_t(kRate) * 2 * kTargetMs / 1000));
        }
    }

    std::thread thread_;
    std::atomic<bool> stop_{true};
    std::wstring deviceId_;
    std::mutex mu_;
    std::vector<int16_t> ring_;  // 48 kHz stereo, interleaved
    bool filling_ = true;
    std::string describe_ = "not started";
    std::atomic<int> underflows_{0}, overflows_{0};
    std::atomic<float> volumeDb_{std::nanf("")};
    std::atomic<bool> wantOutput_{false}, tookOutput_{false};
    bool appliedOutput_ = false;
    std::wstring prevConsole_, prevMedia_;  // the defaults the switch replaced
};

}  // namespace loopback
