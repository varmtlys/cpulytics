#include "app.h"

#include <ctime>
#include <filesystem>
#include <utility>

#include "i18n.h"
#include "util.h"

namespace cpulytics {

void Log::configure(bool on, int max_kb) {
    on_ = on;
    max_bytes_ = (uint64_t)max_kb * 1024;
    if (!on_) out_.close();
}

void Log::write(const std::wstring& line) {
    if (!on_) return;
    const std::filesystem::path p = Core::log_path();
    std::error_code ec;
    if (!out_.is_open()) {
        std::filesystem::create_directories(p.parent_path(), ec);
        const auto sz = std::filesystem::file_size(p, ec);
        const bool fresh = ec || sz > max_bytes_;
        out_.open(p, fresh ? std::ios::trunc : std::ios::app);
        if (!out_) return;
        written_ = fresh ? 0 : sz;  // the cap counts what is already there
    }
    const std::time_t now = std::time(nullptr);
    std::tm t{};
#ifdef _WIN32
    localtime_s(&t, &now);
#else
    localtime_r(&now, &t);
#endif
    char stamp[32];
    std::strftime(stamp, sizeof(stamp), "%Y-%m-%d %H:%M:%S ", &t);
    out_ << stamp << narrow(line) << "\n";
    out_.flush();
    written_ += line.size() + 24;
    if (written_ > max_bytes_) {  // rotate by truncation, one file, no leftovers
        out_.close();
        written_ = 0;
        out_.open(p, std::ios::trunc);
    }
}

std::filesystem::path Core::dir() { return fs_path(Config::path()).parent_path(); }

std::filesystem::path Core::log_path() { return dir() / "cpulytics.log"; }

namespace {

// What is held demoted right now, so that a crash or a kill does not leave
// processes stuck at a lowered priority until the next reboot.
std::filesystem::path state_path() { return Core::dir() / "state.txt"; }

// The name of a level in the language of the interface. The log keeps the english
// one, and a nice value needs no translation.
std::wstring level_label(uint32_t level) {
    const std::wstring name = sys::class_name(level);
    const std::pair<const wchar_t*, Str> known[] = {
        {L"idle", S_LEVEL_IDLE},         {L"below normal", S_LEVEL_BELOW}, {L"normal", S_LEVEL_NORMAL},
        {L"above normal", S_LEVEL_ABOVE}, {L"high", S_LEVEL_HIGH},         {L"background", S_LEVEL_BACKGROUND},
    };
    for (const auto& k : known)
        if (name == k.first) return tr(k.second);
    return name;
}

}  // namespace

// Without a way back, demoting would be a one way street: where the system does
// not let us restore (linux without CAP_SYS_NICE) the app only watches.
Config Core::effective(const Config& c) const {
    Config e = c;
    if (!sys::can_restore()) e.max_steps = 0;
    e.sanitize();
    return e;
}

void Core::init() {
    cfg_ = Config::load();
    set_language(cfg_.language);
    // The setting is the truth: this repairs the entry after the binary was moved,
    // and clears it if the file was edited by hand.
    sys::set_autostart(cfg_.autostart);
    log_.configure(cfg_.log_enabled, cfg_.log_max_kb);
    engine_ = std::make_unique<Engine>(effective(cfg_));
    recover_state();
    log_.write(L"started, version " + widen(CPULYTICS_VERSION));
    if (!sys::can_restore()) log_.write(L"no right to raise a priority back (CAP_SYS_NICE), watching only");
}

void Core::shutdown() {
    if (cfg_.restore_on_exit) restore_all();
    log_.write(L"stopped");
}

void Core::apply(const Config& cfg) {
    cfg_ = cfg;
    set_language(cfg_.language);
    if (!sys::set_autostart(cfg_.autostart)) log_.write(L"could not change the autostart entry");
    log_.configure(cfg_.log_enabled, cfg_.log_max_kb);
    engine_->set_config(effective(cfg_));
    if (!cfg_.enabled) restore_all();
    log_.write(L"settings applied");
}

void Core::set_enabled(bool on) {
    cfg_.enabled = on;
    engine_->set_config(effective(cfg_));
    if (!on) restore_all();
    cfg_.save();
}

void Core::restore_all() {
    int n = 0;
    for (const Held& h : engine_->modified())
        if (sys::apply_step(h.pid, h.orig_class, 0)) ++n;  // also clears EcoQoS
    engine_->forget_all();
    save_state();
    if (n) log_.write(L"restored " + std::to_wstring(n) + L" process(es)");
}

// One line per held process: pid, create time, and the level it had before.
void Core::save_state() {
    const std::filesystem::path p = state_path();
    const auto held = engine_->modified();
    std::error_code ec;
    if (held.empty()) {
        std::filesystem::remove(p, ec);
        return;
    }
    std::string text;
    for (const Held& h : held)
        text += std::to_string(h.pid) + " " + std::to_string(h.create_time) + " " + std::to_string(h.orig_class) + "\n";
    if (!replace_file(p, text)) log_.write(L"could not write state.txt");
}

// Runs once at startup: whatever the previous instance was still holding when it
// was killed is put back, as long as the pid belongs to the same process.
void Core::recover_state() {
    const std::filesystem::path p = state_path();
    std::ifstream in(p);
    if (!in) return;

    std::vector<Held> held;
    uint32_t pid = 0, orig = 0;
    uint64_t created = 0;
    while (in >> pid >> created >> orig) held.push_back({pid, created, orig, 1});
    in.close();

    // The file goes only once the process table is there to act on, otherwise a
    // failed sample would lose track of what is still lowered.
    std::vector<ProcInfo> procs;
    if (!held.empty() && !sampler_.sample(procs)) return;
    std::error_code ec;
    std::filesystem::remove(p, ec);
    int n = 0;
    for (const Held& h : held) {
        for (const ProcInfo& proc : procs) {
            // Same pid and same start time: it really is the process we demoted.
            if (proc.pid == h.pid && proc.create_time == h.create_time) {
                if (sys::apply_step(h.pid, h.orig_class, 0)) ++n;
                break;
            }
        }
    }
    if (n) log_.write(L"restored " + std::to_wstring(n) + L" process(es) held by the previous run");
}

void Core::apply_action(const Action& a, std::wstring& summary, int& count) {
    const bool demote = a.kind == ActionKind::Demote;
    // The level the process had before we ever touched it is the only safe base:
    // reading the current one would ratchet the process down step after step.
    const uint32_t orig = a.from_step > 0 ? engine_->orig_class(a.pid) : sys::priority_class(a.pid);
    const bool eco = cfg_.eco_qos && sys::has_efficiency_cores();
    if (!orig || !sys::apply_step(a.pid, orig, a.to_step, eco)) {
        const bool denied = sys::last_denied();
        engine_->failed(a.pid);  // out of reach, stop trying until it restarts
        if (denied) log_.write(a.name + L" (pid " + std::to_wstring(a.pid) + L"): access denied, needs elevation");
        return;
    }
    engine_->applied(a.pid, a.to_step, orig);

    // A process that already sat at the lowest level takes the step without
    // moving: the engine still needs to count it, the user does not need a
    // notification about it.
    const uint32_t from = sys::class_for_step(orig, a.from_step), to = sys::class_for_step(orig, a.to_step);
    if (from == to) return;

    const std::wstring pct = std::to_wstring((unsigned)(a.percent + 0.5));
    log_.write((demote ? L"demote: " : L"restore: ") + a.name + L" (pid " + std::to_wstring(a.pid) + L") " +
               sys::class_name(from) + L" -> " + sys::class_name(to) + L" at " + pct + L"% avg");
    if (++count <= 3) {
        summary += a.name;
        summary += L" \u2192 ";
        summary += level_label(to);
        summary += L"\n";
    }
}

bool Core::tick(Notice& notice) {
    if (!sampler_.sample(procs_)) return false;
    const auto actions = engine_->update(now_ms(), procs_, sys::foreground_pid(), sys::fullscreen_pid(),
                                         sys::cpu_times());

    std::wstring summary;
    int count = 0, demotions = 0;
    for (const Action& a : actions) {
        if (a.kind == ActionKind::Demote) ++demotions;
        apply_action(a, summary, count);
    }
    if (!count) return false;
    save_state();
    if (!cfg_.notifications) return false;
    if (count > 3) {
        std::wstring more = tr(S_BALLOON_MORE);
        const size_t at = more.find(L"%u");
        if (at != std::wstring::npos) more.replace(at, 2, std::to_wstring(count - 3));
        summary += more + L"\n";
    }
    notice.title = tr(demotions ? S_BALLOON_LOWERED : S_BALLOON_RESTORED);
    notice.text = summary;
    return true;
}

std::wstring Core::header() const {
    std::wstring h = L"cpulytics " CPULYTICS_VERSION_W;
    if (sys::is_elevated()) h += std::wstring(L" (") + tr(S_ADMINISTRATOR) + L")";
    return h;
}

std::wstring Core::tip() const {
    std::wstring tip = L"cpulytics";
    if (!cfg_.enabled) tip += std::wstring(L" (") + tr(S_PAUSED) + L")";
    const auto top = engine_->top(1);
    if (!top.empty())
        tip += L"\n" + std::wstring(tr(S_TOP)) + L": " + top[0].name + L" " +
               std::to_wstring((unsigned)(top[0].percent + 0.5)) + L"%";
    return tip;
}

std::vector<std::wstring> Core::rows(size_t n) const {
    std::vector<std::wstring> out;
    for (const Usage& u : engine_->top(n)) {
        const wchar_t* tag = u.step ? (u.step > 1 ? tr(S_TAG_IDLE) : tr(S_TAG_LOWERED))
                                    : (engine_->is_fullscreen(u.pid) ? tr(S_TAG_FULLSCREEN) : nullptr);
        std::wstring row = u.name + L"  " + std::to_wstring((unsigned)(u.percent + 0.5)) + L"%";
        if (tag) row += L"  [" + std::wstring(tag) + L"]";
        out.push_back(row);
    }
    return out;
}

}  // namespace cpulytics
