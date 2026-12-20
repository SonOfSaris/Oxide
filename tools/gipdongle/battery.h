// SPDX-License-Identifier: GPL-3.0-only
// battery.h: how long a controller's batteries last, learned from use.
//
// A controller reports one of four battery levels and nothing finer (see
// "Battery levels" in tools/gipdongle/README.md). But how long each level lasts
// can be learned: the Book writes down how long every controller is in use at
// each level, and a Profile works out from that where each set of batteries
// began, how long sets like it last, and so how much is left.
//
// The log only ever grows, and holds what happened, not what was concluded.
// The profiles are worked out again from it at every start, so a better
// Profile also learns from everything logged before it.
//
// No Windows and no radio in here, so that tests can run whole battery lives.
#pragma once

#include <algorithm>
#include <array>
#include <cstdint>
#include <cstdio>
#include <ctime>
#include <map>
#include <string>
#include <vector>

namespace battery {

using Mac = std::array<uint8_t, 6>;

// What to show for a controller.
struct Estimate {
    bool known = false;         // it has reported a level
    bool rechargeable = false;  // medium is as high as these AAs go: told so, or learned
    int level = 0;              // 0 critical, 1 low, 2 medium, 3 full
    bool checking = false;      // the level went up by one: charged, or only rested?
    bool learned = false;       // `fill` comes from earlier sets, not just from the level
    double fill = 0;            // 0-1
    double secondsLeft = -1;    // of use; -1 while not known
    double secondsUsed = 0;     // since this set was put in, or since it was first seen
    bool fromStart = false;     // it was seen from new or fully charged
    int sets = 0;               // earlier sets of this kind that were used up
};

// The bar for a level alone, as MS-GIPUSB describes them (3.1.5.5.2.2.1).
constexpr double kLevelFill[4] = {0.05, 0.25, 0.5, 1.0};

class Profile {
public:
    // Batteries recover a little while a controller is off, and can report one
    // level more for a while. A set counts as new once the level has stayed up
    // for this long in use.
    static constexpr double kSettleS = 30 * 60;
    // A dip under load (rumble) is not a lower level until it has lasted this long.
    static constexpr double kDipS = 120;
    // It was a dip after all, a long one, if the level is back for this long,
    // short dips aside, without the controller having been off.
    static constexpr double kBackS = 10 * 60;
    static constexpr size_t kKeepSets = 12, kMedianOf = 5;

    // The controller connected. Only while it was off can its batteries have
    // been changed, or AAs charged.
    void On() { wasOff_ = true; }

    // It was in use for `seconds` with this status byte. `told` is the
    // controller's Rechargeable AAs setting.
    void Use(int status, double seconds, bool told) {
        const int type = (status >> 2) & 3, level = status & 3;
        if (type == 0) return;  // on its cable, without batteries
        const bool kit = type == 2;
        if (!run_.on || run_.kit != kit) {  // the first seen of it, or another kind altogether
            if (run_.on) Retire(held_.on ? held_ : run_);
            held_ = Run{};
            run_ = Start(level, kit, false);
            wasOff_ = false;
        }
        told_ = run_.told = told;
        last_ = level;
        if (level >= run_.level) {  // only a dip, if it reported less before
            run_.secs[run_.level] += below_;
            below_ = 0;
            belowTop_ = 0;
        }
        if (level > run_.level && run_.level == run_.start && run_.Total() < kDipS) {
            // Its first report was the dip: this is where the set began.
            const double so = run_.Total();
            run_.secs[run_.level] = 0;
            run_.start = run_.level = level;
            run_.secs[level] = so;
        }
        if (level <= run_.level) above_ = std::max(0.0, above_ - seconds);  // short dips don't undo it
        if (level == run_.level) wasOff_ = false;

        if (level > run_.level && (wasOff_ || kit)) {  // charged, changed, or rested
            if (!held_.on) held_ = run_;
            run_ = Start(level, kit, true);
            run_.told = told;
            wasOff_ = false;
            above_ = 0;
        } else if (level > run_.level) {
            above_ += seconds;
            if (above_ >= kBackS) {
                for (int l = run_.level; l < level; ++l) {
                    run_.secs[level] += run_.secs[l];
                    run_.secs[l] = 0;
                }
                run_.level = level;
                above_ = 0;
            }
        } else if (level < run_.level) {
            below_ += seconds;
            belowTop_ = std::max(belowTop_, level);
            if (below_ < kDipS) return;  // it may be a dip; counted once it is not
            // The level it fell to is the highest of these: the last report may
            // itself be a dip, from there.
            const int to = belowTop_;
            seconds = below_;
            below_ = 0;
            belowTop_ = 0;
            if (held_.on && to <= held_.level) {  // only rested: the old set goes on
                held_.secs[held_.level] += run_.Total();
                run_ = held_;
                run_.told = told;
                held_ = Run{};
            }
            run_.level = std::min(run_.level, to);
        }
        run_.secs[run_.level] += seconds;
        if (held_.on && run_.Total() >= kSettleS) {  // it stayed up: the old set is done
            Retire(held_);
            held_ = Run{};
        }
    }

    // The user says the batteries are new, or fully charged.
    void New() {
        if (held_.on) {  // it was being checked: so they were
            Retire(held_);
            held_ = Run{};
        } else if (run_.on) {
            const bool kit = run_.kit;
            Retire(run_);
            run_ = Start(last_, kit, true);
            run_.told = told_;
        } else {
            return;
        }
        run_.said = true;
        wasOff_ = false;
        below_ = above_ = 0;
        belowTop_ = 0;
    }

    // Whether medium is as high as its AAs go: the user said so, or marked a
    // set as new that began at medium, or the last two sets both did.
    bool Rechargeable() const {
        if (run_.kit) return false;
        if (told_ || (run_.said && TopsAtMedium(run_))) return true;
        int seen = 0;
        auto agrees = [&](const Run& r) {  // false once one of the two does not
            if (seen == 2 || r.kit || !r.reset || (!TopsAtMedium(r) && !TopsAtFull(r))) return true;
            ++seen;
            return TopsAtMedium(r);
        };
        bool all = agrees(run_);
        for (size_t i = sets_.size(); i-- > 0 && all;) all = agrees(sets_[i]);
        return all && seen == 2;
    }

    Estimate Now() const {
        Estimate e;
        if (!run_.on) return e;
        e.known = true;
        e.rechargeable = Rechargeable();
        const int kind = KindOf(run_), top = Top(kind);
        const int at = std::min(run_.level, top);
        e.level = e.rechargeable && at == 2 ? 3 : at;
        e.fill = kLevelFill[e.level];
        e.secondsUsed = run_.Total() + below_;
        e.fromStart = Began(run_, top, top);
        e.checking = held_.on && !run_.said && run_.level - held_.level < 2;
        if (e.checking) {
            e.level = at;  // full only once it is sure
            e.fill = kLevelFill[at];
            return e;
        }
        // How long each level lasts, from the earlier sets.
        double lasts[4] = {}, below = 0, all = 0;
        bool know[4] = {}, knowBelow = true, knowAll = true;
        for (int l = 0; l <= top; ++l) {
            std::vector<double> v = Lasted(kind, l);
            know[l] = !v.empty();
            lasts[l] = Median(v);
            all += lasts[l];
            knowAll = knowAll && know[l];
            if (l < at) {
                below += lasts[l];
                knowBelow = knowBelow && know[l];
            }
        }
        e.sets = int(Lasted(kind, 0).size());
        if (!know[at] || !knowBelow || !Began(run_, at, top)) return e;
        const double used = Secs(run_, at, top) + below_;
        // Longer than usual at this level: nearly done with it, not past it.
        e.secondsLeft = std::max(lasts[at] - used, 0.05 * lasts[at]) + below;
        if (knowAll && all > 0) {
            e.learned = true;
            e.fill = std::clamp(e.secondsLeft / all, 0.01, 1.0);
        }
        return e;
    }

private:
    // One set of batteries, or one charge, for as long as it was in.
    struct Run {
        bool on = false;
        bool kit = false;    // a battery kit; otherwise AAs
        bool told = false;   // the Rechargeable AAs setting while it was in
        bool reset = false;  // it was put in, or charged, while we knew the controller
        bool said = false;   // the user said it was new
        int start = 0, level = 0;  // its first level, and its lowest so far
        double secs[4] = {};       // in use at each level
        double Total() const { return secs[0] + secs[1] + secs[2] + secs[3]; }
    };
    enum { kOrdinary, kRechargeable, kKit };

    static Run Start(int level, bool kit, bool reset) {
        Run r;
        r.on = true;
        r.kit = kit;
        r.reset = reset;
        r.start = r.level = level;
        return r;
    }

    // Rechargeable AAs straight from the charger can report full for a moment.
    static bool TopsAtMedium(const Run& r) {
        return r.reset && (r.start == 2 || (r.start == 3 && r.level < 3 && r.secs[3] < kSettleS));
    }
    static bool TopsAtFull(const Run& r) { return r.reset && r.start == 3 && r.secs[3] >= kSettleS; }

    int KindOf(const Run& r) const {
        if (r.kit) return kKit;
        if (r.told || (r.said && TopsAtMedium(r))) return kRechargeable;
        if (TopsAtFull(r)) return kOrdinary;
        return Rechargeable() ? kRechargeable : kOrdinary;
    }
    static int Top(int kind) { return kind == kRechargeable ? 2 : 3; }

    // For a kind that tops at medium, a moment at full is part of medium.
    static double Secs(const Run& r, int level, int top) {
        return r.secs[level] + (level == top && top == 2 ? r.secs[3] : 0);
    }
    // Was this level seen from its beginning? It was if a higher one came
    // before it. The first level of a set only counts if it is the top one:
    // that is how earlier full sets began, so this one was full too.
    static bool Began(const Run& r, int level, int top) {
        const int start = std::min(r.start, top);
        return level < start || (level == start && r.reset && (level == top || r.said));
    }

    void Retire(const Run& r) {
        if (r.Total() < kDipS) return;
        sets_.push_back(r);
        if (sets_.size() > kKeepSets) sets_.erase(sets_.begin());
    }

    // How long `level` lasted in each earlier set of this kind that had it from
    // beginning to end, newest first. Critical ends with the set.
    std::vector<double> Lasted(int kind, int level) const {
        std::vector<double> v;
        const int top = Top(kind);
        for (size_t i = sets_.size(); i-- > 0 && v.size() < kMedianOf;) {
            const Run& r = sets_[i];
            const bool ended = level > r.level || r.level == 0;
            if (KindOf(r) == kind && ended && Began(r, level, top)) v.push_back(Secs(r, level, top));
        }
        return v;
    }
    static double Median(std::vector<double> v) {
        if (v.empty()) return 0;
        std::sort(v.begin(), v.end());
        const size_t n = v.size();
        return n % 2 ? v[n / 2] : (v[n / 2 - 1] + v[n / 2]) / 2;
    }

    Run run_;                 // the set in it now
    Run held_;                // the one before, while it is not sure that it is gone
    std::vector<Run> sets_;   // the ones before that, oldest first
    bool told_ = false, wasOff_ = false;
    int last_ = 0;            // the level last reported
    double below_ = 0;        // how long it has now reported less than run_.level,
    int belowTop_ = 0;        // and the highest level it reported in that time
    double above_ = 0;        // how long it has now reported more than run_.level
};

// Every controller's profile, and the log behind them. Times are in
// milliseconds of any steady clock.
class Book {
public:
    // Reads the log and goes on writing to it. Without this, nothing is kept.
    void Open(const std::wstring& path) {
        path_ = path;
        FILE* f = nullptr;
        if (_wfopen_s(&f, path.c_str(), L"r") != 0 || !f) return;
        char line[256];
        while (fgets(line, sizeof line, f)) Replay(line);
        fclose(f);
    }

    // A status packet. The first one after the controller connects starts its
    // time in use.
    void Status(const Mac& addr, int status, bool told, uint64_t now) {
        Live& l = live_[addr];
        if (!l.on) {
            l = Live{};
            l.on = true;
            l.status = status;
            l.told = told;
            l.at = l.written = now;
            profiles_[addr].On();
            Write(addr, "on", l);
        } else if (status != l.status) {
            Count(addr, l, now);
            Flush(addr, l, now);
            l.status = status;
        }
        profiles_[addr].Use(status, 0, l.told);
    }

    // Called often while it is connected: how hard its motors work (0-1, the
    // four of them averaged), and whether its headset plays. Both are only
    // written down, for a profile that weighs them one day.
    void Load(const Mac& addr, double rumble, bool audio, bool told, uint64_t now) {
        auto it = live_.find(addr);
        if (it == live_.end() || !it->second.on) return;
        Live& l = it->second;
        if (told != l.told) {
            Count(addr, l, now);
            Flush(addr, l, now);
            l.told = told;
        }
        const double dt = Elapsed(l.loadAt, now);
        l.loadAt = now;
        l.rumble += rumble * dt;
        if (audio) l.audio += dt;
        if (now - l.at >= 1000) Count(addr, l, now);
        if (now - l.written >= kWriteMs) Flush(addr, l, now);
    }

    void Left(const Mac& addr, uint64_t now) {
        auto it = live_.find(addr);
        if (it == live_.end() || !it->second.on) return;
        Count(addr, it->second, now);
        Flush(addr, it->second, now);
        Write(addr, "off", it->second);
        it->second.on = false;
    }

    // The user says its batteries are new, or fully charged.
    void New(const Mac& addr, uint64_t now) {
        auto it = live_.find(addr);
        if (it == live_.end() || !it->second.on) return;
        Count(addr, it->second, now);
        Flush(addr, it->second, now);
        Write(addr, "new", it->second);
        profiles_[addr].New();
    }

    Estimate Get(const Mac& addr) const {
        const auto it = profiles_.find(addr);
        return it == profiles_.end() ? Estimate{} : it->second.Now();
    }
    bool Rechargeable(const Mac& addr) const {
        const auto it = profiles_.find(addr);
        return it != profiles_.end() && it->second.Rechargeable();
    }
    bool WriteFailed() const { return failed_; }

private:
    static constexpr uint64_t kWriteMs = 5 * 60 * 1000;  // the most that a crash can lose
    struct Live {
        bool on = false, told = false;
        int status = 0;
        uint64_t at = 0, written = 0, loadAt = 0;  // counted, written down and loads added up to here
        double seconds = 0, rumble = 0, audio = 0;  // since it was last written down
    };

    // Nothing is counted across a gap: the PC slept, and the controller was off.
    static double Elapsed(uint64_t from, uint64_t now) {
        return from && now > from && now - from < 60000 ? double(now - from) / 1000 : 0;
    }
    void Count(const Mac& addr, Live& l, uint64_t now) {
        const double dt = Elapsed(l.at, now);
        l.at = now;
        l.seconds += dt;
        profiles_[addr].Use(l.status, dt, l.told);
    }
    void Flush(const Mac& addr, Live& l, uint64_t now) {
        if (l.seconds > 0) Write(addr, "use", l);
        l.seconds = l.rumble = l.audio = 0;
        l.written = now;
    }

    void Write(const Mac& addr, const char* what, const Live& l) {
        if (path_.empty()) return;
        FILE* f = nullptr;
        if (_wfopen_s(&f, path_.c_str(), L"a") != 0 || !f) {
            failed_ = true;
            return;
        }
        fseek(f, 0, SEEK_END);
        if (ftell(f) == 0)
            fprintf(f, "# time (UTC),controller,what,status byte,seconds in use,rumble (full-strength seconds),"
                       "headset (seconds),rechargeable AAs\n");
        const time_t t = time(nullptr);
        tm u = {};
        gmtime_s(&u, &t);
        failed_ = fprintf(f, "%04d-%02d-%02dT%02d:%02d:%02dZ,%02x:%02x:%02x:%02x:%02x:%02x,%s,%02X,%.1f,%.1f,%.1f,%d\n",
                          u.tm_year + 1900, u.tm_mon + 1, u.tm_mday, u.tm_hour, u.tm_min, u.tm_sec, addr[0], addr[1],
                          addr[2], addr[3], addr[4], addr[5], what, unsigned(l.status), l.seconds, l.rumble, l.audio,
                          l.told ? 1 : 0) < 0;
        failed_ = fclose(f) != 0 || failed_;
    }

    // One line of the log. A line cut short by a crash, or edited, is skipped.
    void Replay(const char* line) {
        unsigned m[6], status;
        char what[8] = {};
        double seconds, rumble, audio;
        int told;
        if (sscanf_s(line, "%*[^,],%x:%x:%x:%x:%x:%x,%7[a-z],%x,%lf,%lf,%lf,%d", &m[0], &m[1], &m[2], &m[3], &m[4],
                     &m[5], what, unsigned(sizeof what), &status, &seconds, &rumble, &audio, &told) != 12 ||
            status > 255 || !(seconds >= 0 && seconds <= 3600))
            return;
        Mac addr;
        for (int i = 0; i < 6; ++i) {
            if (m[i] > 255) return;
            addr[size_t(i)] = uint8_t(m[i]);
        }
        Profile& p = profiles_[addr];
        const std::string w = what;
        if (w == "on") {
            p.On();
            p.Use(int(status), 0, told != 0);
        } else if (w == "use") {
            p.Use(int(status), seconds, told != 0);
        } else if (w == "new") {
            p.New();
        }
    }

    std::wstring path_;
    bool failed_ = false;
    std::map<Mac, Profile> profiles_;
    std::map<Mac, Live> live_;  // the controllers connected now
};

}  // namespace battery
