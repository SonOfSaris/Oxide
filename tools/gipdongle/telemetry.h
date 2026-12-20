// SPDX-License-Identifier: GPL-3.0-only
// telemetry.h: the numbers a controller gives for GIP's Get Telemetry Data
// (MS-GIPUSB 3.1.5.5.10.3.1), and a log of them.
//
// A reply is a list of records, each a 16-bit tag and a 32-bit value.
// Microsoft does not say what any tag means. The log is for finding out: above
// all, whether one of them follows the battery (see "Telemetry" in
// tools/gipdongle/README.md).
//
// No Windows and no radio in here, so that tests can feed it replies.
#pragma once

#include <algorithm>
#include <array>
#include <cstdint>
#include <cstdio>
#include <ctime>
#include <string>
#include <utility>
#include <vector>

namespace telemetry {

using Records = std::vector<std::pair<uint16_t, uint32_t>>;  // tag and value, in the reply's order

// The records in a reply, after its subcommand and status bytes. False if it is
// not a whole number of records; `out` then has the whole ones.
inline bool Parse(const uint8_t* d, size_t len, Records* out) {
    out->clear();
    for (size_t i = 0; i + 6 <= len; i += 6)
        out->push_back({uint16_t(d[i] | d[i + 1] << 8),
                        uint32_t(d[i + 2]) | uint32_t(d[i + 3]) << 8 | uint32_t(d[i + 4]) << 16 | uint32_t(d[i + 5]) << 24});
    return len % 6 == 0;
}

// "0012=2431 C001=7": tags in hex, values in decimal.
inline std::string Text(const Records& r, const char* separator = " ") {
    std::string s;
    char b[24];
    for (const auto& x : r) {
        snprintf(b, sizeof b, "%04X=%u", unsigned(x.first), unsigned(x.second));
        s += (s.empty() ? "" : separator) + std::string(b);
    }
    return s;
}

// Those in `now` that are new or have changed since `before`.
inline Records Changed(const Records& before, const Records& now) {
    Records r;
    for (const auto& x : now) {
        bool same = false;
        for (const auto& y : before) same = same || x == y;
        if (!same) r.push_back(x);
    }
    return r;
}

// What was pressed and moved between two replies, from the input reports: a
// counter that went up in the same time is likely to count one of these.
struct Moved {
    uint16_t buttons = 0, lt = 0, rt = 0;  // every button that was down, the furthest the triggers went
    bool guide = false;                    // the Xbox button
    int16_t low[4] = {}, high[4] = {};     // how far the sticks went: left x and y, right x and y

    void Input(uint16_t b, uint16_t l, uint16_t r, const int16_t* sticks) {
        buttons |= b;
        lt = std::max(lt, l);
        rt = std::max(rt, r);
        for (int i = 0; i < 4; ++i) {
            low[i] = std::min(low[i], sticks[i]);
            high[i] = std::max(high[i], sticks[i]);
        }
    }
    std::string Text() const {
        char b[160];
        snprintf(b, sizeof b, "buttons=%04X guide=%d LT=%u RT=%u LX=%d..%d LY=%d..%d RX=%d..%d RY=%d..%d", unsigned(buttons),
                 guide ? 1 : 0, unsigned(lt), unsigned(rt), low[0], high[0], low[1], high[1], low[2], high[2], low[3],
                 high[3]);
        return b;
    }
};

// One line for each reply. Without a path, nothing is written.
class Log {
public:
    void Open(const std::wstring& path) { path_ = path; }

    // `status` is the GIP status byte, with the battery level; `rumble` is how
    // hard the motors work (0-1), as that pulls a battery's voltage down.
    void Write(const std::array<uint8_t, 6>& a, int status, double rumble, const std::string& values) {
        if (path_.empty()) return;
        FILE* f = nullptr;
        if (_wfopen_s(&f, path_.c_str(), L"a") != 0 || !f) {
            failed_ = true;
            return;
        }
        fseek(f, 0, SEEK_END);
        if (ftell(f) == 0) fprintf(f, "# time (UTC),controller,status byte,rumble (0-1),values (tag in hex=value)\n");
        const time_t t = time(nullptr);
        tm u = {};
        gmtime_s(&u, &t);
        failed_ = fprintf(f, "%04d-%02d-%02dT%02d:%02d:%02dZ,%02x:%02x:%02x:%02x:%02x:%02x,%02X,%.2f,%s\n", u.tm_year + 1900,
                          u.tm_mon + 1, u.tm_mday, u.tm_hour, u.tm_min, u.tm_sec, a[0], a[1], a[2], a[3], a[4], a[5],
                          unsigned(status & 0xFF), rumble, values.c_str()) < 0;
        failed_ = fclose(f) != 0 || failed_;
    }
    bool WriteFailed() const { return failed_; }

private:
    std::wstring path_;
    bool failed_ = false;
};

}  // namespace telemetry
