#include "engine.h"

#include <algorithm>
#include <thread>

#include "util.h"

namespace cpulytics {

Engine::Engine(const Config& cfg, unsigned cpu_count) : cfg_(cfg) {
    cpus_ = cpu_count ? cpu_count : std::max(1u, std::thread::hardware_concurrency());
}

void Engine::set_config(const Config& cfg) {
    cfg_ = cfg;
    // A shorter window must not leave stale points behind.
    const uint64_t win = (uint64_t)cfg_.window_seconds * 1000;
    for (auto& kv : procs_) {
        auto& h = kv.second.hist;
        while (h.size() > 2 && h.back().t - h.front().t > win) h.pop_front();
    }
}

bool Engine::whitelisted(const std::wstring& name) const {
    if (cfg_.whitelist.empty()) return false;  // the usual case, no copy per process per tick
    const std::wstring n = lower(name);
    for (const auto& w : cfg_.whitelist)
        if (w == n) return true;
    return false;
}

int Engine::max_steps_for(const Track& t) const {
    // A game owns the screen, so its cap wins over the system one it can never have.
    if (t.fullscreen) return std::min(cfg_.fullscreen_max_steps, cfg_.max_steps);
    if (t.system) return std::min(cfg_.system_max_steps, cfg_.max_steps);
    return cfg_.max_steps;
}

bool Engine::is_fullscreen(uint32_t pid) const {
    auto it = procs_.find(pid);
    return it != procs_.end() && it->second.fullscreen;
}

double Engine::window_percent(const Track& t) const {
    if (t.hist.size() < 2) return 0.0;
    const uint64_t dt = t.hist.back().t - t.hist.front().t;
    if (dt == 0) return 0.0;
    const uint64_t dcpu = t.hist.back().cpu - t.hist.front().cpu;  // 100 ns ticks
    const double busy_ms = (double)dcpu / 10000.0;
    return 100.0 * busy_ms / ((double)dt * (double)cpus_);
}

// The topmost process of the same program above this one. A browser owns its window
// with one process and does the work in dozens of children, all of them share a root.
// Only the same program counts: a terminal is the parent of every build started in
// it, and the desktop shell of nearly everything.
uint32_t Engine::app_root(uint32_t pid) const {
    // Either sign is enough: some children are renamed, others are sandboxed and
    // do not let anyone see their executable.
    const auto same_program = [](const Track& a, const Track& b) {
        return a.name == b.name || (!a.app.empty() && a.app == b.app);
    };
    auto it = procs_.find(pid);
    if (it == procs_.end()) return 0;
    for (int depth = 0; depth < 32; ++depth) {  // recycled pids could form a loop
        auto up = procs_.find(it->second.parent);
        // A parent younger than its child is another process with a recycled pid.
        if (up == procs_.end() || up == it || !same_program(up->second, it->second) ||
            up->second.age_ms < it->second.age_ms)
            break;
        it = up;
    }
    return it->first;
}

// A priority only decides who goes first when there is a queue. The load is taken
// over a few seconds, so neither one spike nor one gap between two flips it.
bool Engine::machine_is_busy(uint64_t now, const CpuTimes& cpu) {
    constexpr uint64_t kLoadMs = 10000;
    if (!cpu.total) {
        load_.clear();
        return true;
    }
    if (!load_.empty() && (cpu.total < load_.back().cpu.total || cpu.busy < load_.back().cpu.busy)) load_.clear();
    load_.push_back({now, cpu});
    while (load_.size() > 2 && now - load_[1].t >= kLoadMs) load_.pop_front();
    if (cfg_.min_load_percent <= 0.0) return true;
    const uint64_t total = cpu.total - load_.front().cpu.total;
    return total && 100.0 * (double)(cpu.busy - load_.front().cpu.busy) / (double)total >= cfg_.min_load_percent;
}

std::vector<Action> Engine::update(uint64_t now, const std::vector<ProcInfo>& procs, uint32_t foreground_pid,
                                   uint32_t fullscreen_pid, const CpuTimes& cpu) {
    const uint64_t win_ms = (uint64_t)cfg_.window_seconds * 1000;

    for (const ProcInfo& p : procs) {
        Track& t = procs_[p.pid];
        if (t.create_time != p.create_time) {
            // Fresh process, or a recycled pid: everything we knew is void.
            t = Track{};
            t.create_time = p.create_time;
        }
        t.name = p.name;
        t.app = p.app;
        t.parent = p.parent;
        t.system = p.system;
        t.critical = p.critical;
        t.last_seen = now;
        t.age_ms = p.age_ms;
        // Sticky: a game stays a game after alt-tab, when its window is no longer
        // the one covering the screen.
        if (fullscreen_pid && p.pid == fullscreen_pid) t.fullscreen = true;
        // A CPU counter can only grow; anything else means we are looking at
        // another process, so the history is dropped rather than trusted.
        if (!t.hist.empty() && (p.cpu_time < t.hist.back().cpu || now < t.hist.back().t)) t.hist.clear();
        t.hist.push_back({now, p.cpu_time});
        while (t.hist.size() > 2 && now - t.hist.front().t > win_ms) t.hist.pop_front();
        t.percent = window_percent(t);
    }

    // Processes that vanished are dropped: the map never grows past what is alive.
    for (auto it = procs_.begin(); it != procs_.end();) {
        if (it->second.last_seen != now) it = procs_.erase(it);
        else ++it;
    }
    // Paranoid upper bound in case a machine really runs that many processes:
    // the quietest untouched entries go first.
    if (procs_.size() > (size_t)cfg_.max_tracked) {
        std::vector<std::pair<double, uint32_t>> quiet;
        quiet.reserve(procs_.size());
        for (const auto& kv : procs_)
            if (kv.second.step == 0) quiet.push_back({kv.second.percent, kv.first});
        std::sort(quiet.begin(), quiet.end());
        for (size_t i = 0; i < quiet.size() && procs_.size() > (size_t)cfg_.max_tracked; ++i)
            procs_.erase(quiet[i].second);
    }

    const bool busy = machine_is_busy(now, cpu);

    std::vector<Action> out;
    if (!cfg_.enabled) return out;

    const uint64_t min_hist_ms = (uint64_t)cfg_.min_history_seconds * 1000;
    const uint64_t cooldown_ms = (uint64_t)cfg_.action_cooldown_seconds * 1000;
    const uint64_t grace_ms = (uint64_t)cfg_.startup_grace_seconds * 1000;
    const uint64_t calm_ms = (uint64_t)cfg_.restore_after_seconds * 1000;
    const uint32_t front = cfg_.protect_foreground && foreground_pid ? app_root(foreground_pid) : 0;

    for (auto& kv : procs_) {
        Track& t = kv.second;
        const uint32_t pid = kv.first;
        if (t.critical || t.blocked) continue;
        if (whitelisted(t.name)) {
            // Added to the whitelist while it was already demoted: let it go.
            if (t.step > 0) out.push_back({ActionKind::Restore, pid, t.name, t.step, 0, t.percent, t.system});
            continue;
        }

        const bool foreground = front && app_root(pid) == front;

        // The program the user just switched to gets its priority back at once -
        // whatever it is doing, it is doing it for them.
        if (foreground && t.step > 0) {
            out.push_back({ActionKind::Restore, pid, t.name, t.step, 0, t.percent, t.system});
            continue;
        }

        if (t.hist.size() < 2) continue;
        const uint64_t span = t.hist.back().t - t.hist.front().t;

        if (t.percent <= cfg_.restore_percent) {
            if (t.calm_since == 0) t.calm_since = now;
        } else {
            t.calm_since = 0;
        }

        const bool cooled = now - t.last_action >= cooldown_ms;

        // The cap can be lowered while a process is already demoted (settings
        // changed, or it just went fullscreen): give the steps back immediately.
        if (t.step > max_steps_for(t)) {
            out.push_back({ActionKind::Restore, pid, t.name, t.step, max_steps_for(t), t.percent, t.system});
            continue;
        }

        if (t.step > 0 && t.calm_since && now - t.calm_since >= calm_ms && cooled) {
            out.push_back({ActionKind::Restore, pid, t.name, t.step, t.step - 1, t.percent, t.system});
            continue;
        }

        if (span < min_hist_ms) continue;                 // not enough data to accuse anyone
        if (t.age_ms < grace_ms) continue;  // still in its startup burst
        if (foreground) continue;
        if (!busy) continue;  // nobody is waiting for the cpu, a demotion would help no one
        if (t.percent < cfg_.demote_percent) continue;
        if (t.step >= max_steps_for(t) || !cooled) continue;

        out.push_back({ActionKind::Demote, pid, t.name, t.step, t.step + 1, t.percent, t.system});
    }
    return out;
}

void Engine::applied(uint32_t pid, int step, uint32_t orig_class) {
    auto it = procs_.find(pid);
    if (it == procs_.end()) return;
    Track& t = it->second;
    if (t.step == 0 && step > 0 && orig_class) t.orig_class = orig_class;
    t.step = step;
    if (step == 0) t.orig_class = 0;
    t.last_action = t.hist.empty() ? 0 : t.hist.back().t;
    t.calm_since = 0;
}

void Engine::failed(uint32_t pid) {
    auto it = procs_.find(pid);
    if (it != procs_.end()) it->second.blocked = true;
}

std::vector<Held> Engine::modified() const {
    std::vector<Held> v;
    for (const auto& kv : procs_)
        if (kv.second.step > 0 && kv.second.orig_class)
            v.push_back({kv.first, kv.second.create_time, kv.second.orig_class, kv.second.step});
    return v;
}

uint32_t Engine::orig_class(uint32_t pid) const {
    auto it = procs_.find(pid);
    return it == procs_.end() ? 0 : it->second.orig_class;
}

void Engine::forget_all() {
    for (auto& kv : procs_) {
        Track& t = kv.second;
        // A restore is a change like any other: without starting the cooldown the
        // very next sample would demote the same process again.
        if (t.step > 0 && !t.hist.empty()) t.last_action = t.hist.back().t;
        t.step = 0;
        t.orig_class = 0;
        t.calm_since = 0;
    }
}

std::vector<Usage> Engine::top(size_t n) const {
    std::vector<Usage> v;
    v.reserve(procs_.size());
    for (const auto& kv : procs_) v.push_back({kv.first, kv.second.name, kv.second.percent, kv.second.step});
    std::sort(v.begin(), v.end(), [](const Usage& a, const Usage& b) { return a.percent > b.percent; });
    if (v.size() > n) v.resize(n);
    return v;
}

}  // namespace cpulytics
