// End to end test against the real process table: this binary starts a copy of
// itself that burns a core, then runs the real sampler and the real engine over
// it and checks that the child is actually demoted and, once it goes quiet,
// actually restored. The same file runs on windows, linux and macos; what only
// exists on one of them is guarded.
#ifdef _WIN32
#include <windows.h>
#else
#include <signal.h>
#include <sys/wait.h>
#include <unistd.h>
#endif

#include <chrono>
#include <cstdio>
#include <string>
#include <thread>
#include <vector>

#include "config.h"
#include "i18n.h"
#include "engine.h"
#include "sysinfo.h"
#include "util.h"
#ifdef _WIN32
#include "theme.h"
#endif

using namespace cpulytics;

namespace {

int g_failed = 0;

#define CHECK(cond)                                                     \
    do {                                                                \
        if (!(cond)) {                                                  \
            std::printf("FAIL %s:%d  %s\n", __FILE__, __LINE__, #cond); \
            ++g_failed;                                                 \
        }                                                               \
    } while (0)

constexpr int kBurnSeconds = 10;

void sleep_ms(int ms) { std::this_thread::sleep_for(std::chrono::milliseconds(ms)); }

uint32_t self_pid() {
#ifdef _WIN32
    return GetCurrentProcessId();
#else
    return (uint32_t)getpid();
#endif
}

void burn() {
    const uint64_t until = now_ms() + kBurnSeconds * 1000;
    volatile double x = 1.0;
    while (now_ms() < until) {
        for (int i = 0; i < 100000; ++i) x = x * 1.000001 + 0.5;
    }
    sleep_ms(120000);  // stay alive and idle until the parent kills us
}

Config test_config() {
    Config c;
    c.sample_interval_ms = 200;
    c.window_seconds = 6;
    c.min_history_seconds = 3;
    c.demote_percent = 4.0;  // one busy core is well above this on any core count
    c.restore_percent = 2.0;
    c.startup_grace_seconds = 0;
    c.action_cooldown_seconds = 1;
    c.restore_after_seconds = 2;
    c.max_steps = 1;
    c.protect_foreground = false;
    c.sanitize();
    return c;
}

#ifdef _WIN32
struct Child {
    PROCESS_INFORMATION pi{};
    uint32_t pid() const { return pi.dwProcessId; }
    void kill() {
        if (!pi.hProcess) return;
        TerminateProcess(pi.hProcess, 0);
        WaitForSingleObject(pi.hProcess, 5000);
        CloseHandle(pi.hProcess);
        CloseHandle(pi.hThread);
        pi = {};
    }
    ~Child() { kill(); }
};

bool spawn(Child& c) {
    wchar_t exe[MAX_PATH];
    if (!GetModuleFileNameW(nullptr, exe, MAX_PATH)) return false;
    std::wstring cmd = L"\"" + std::wstring(exe) + L"\" --burn";
    STARTUPINFOW si{};
    si.cb = sizeof(si);
    return CreateProcessW(nullptr, &cmd[0], nullptr, nullptr, FALSE, CREATE_NO_WINDOW, nullptr, nullptr, &si, &c.pi) != 0;
}
#else
struct Child {
    pid_t id = 0;
    uint32_t pid() const { return (uint32_t)id; }
    void kill() {
        if (id <= 0) return;
        ::kill(id, SIGKILL);
        waitpid(id, nullptr, 0);
        id = 0;
    }
    ~Child() { kill(); }
};

// A fork is the same program already: no path to find, no arguments to pass.
bool spawn(Child& c) {
    std::fflush(stdout);
    c.id = fork();
    if (c.id == 0) {
        burn();
        _exit(0);
    }
    return c.id > 0;
}
#endif

// Samples until this very process gets an action of this kind, false when the
// deadline passes first. Other busy processes are acted on as well meanwhile, and
// what happens to them must not end the wait.
bool pump(Engine& eng, sys::Sampler& sampler, const Config& cfg, int seconds, uint32_t pid, ActionKind kind) {
    bool seen = false;
    std::vector<ProcInfo> procs;
    const uint64_t deadline = now_ms() + (uint64_t)seconds * 1000;
    while (now_ms() < deadline) {
        sleep_ms(cfg.sample_interval_ms);
        if (!sampler.sample(procs)) continue;
        for (const Action& a : eng.update(now_ms(), procs, 0)) {
            const uint32_t orig = a.from_step > 0 ? eng.orig_class(a.pid) : sys::priority_class(a.pid);
            if (!orig || !sys::apply_step(a.pid, orig, a.to_step)) {
                eng.failed(a.pid);
                continue;
            }
            eng.applied(a.pid, a.to_step, orig);
            if (a.pid == pid && a.kind == kind) seen = true;
        }
        if (seen) return true;
    }
    return false;
}

// The test drives the real engine over the real process table, so it can demote
// something else that happens to be busy. Whatever it touched is put back.
void restore_everything(Engine& eng) {
    for (const Held& h : eng.modified()) sys::apply_step(h.pid, h.orig_class, 0);
    eng.forget_all();
}

void test_sampler_sees_this_process() {
    sys::Sampler s;
    std::vector<ProcInfo> procs;
    CHECK(s.sample(procs));
    CHECK(procs.size() > 10);

    const uint32_t self = self_pid();
    bool found_self = false, found_critical = false;
    for (const ProcInfo& p : procs) {
        if (p.pid == self) {
            found_self = true;
            CHECK(p.critical);  // we never manage ourselves
            CHECK(!p.name.empty());
        }
        // One process every session depends on, per system.
#ifdef _WIN32
        if (lower(p.name) == L"csrss.exe" || lower(p.name) == L"lsass.exe") found_critical = p.critical;
#else
        if (p.pid == 1) found_critical = p.critical;
#endif
    }
    CHECK(found_self);
#ifdef __APPLE__
    (void)found_critical;  // launchd belongs to root, an unprivileged sampler does not see it
#else
    CHECK(found_critical);
#endif
}

void test_machine_load_is_read() {
    const CpuTimes a = sys::cpu_times();
    sleep_ms(500);
    const CpuTimes b = sys::cpu_times();
    CHECK(a.total > 0 && b.total > a.total);
    CHECK(b.busy >= a.busy && b.busy - a.busy <= b.total - a.total);
}

// The child runs the same program and names us as its parent, which is all the
// foreground protection needs to see a program as a whole.
void test_child_is_seen_as_part_of_the_program() {
    Child child;
    if (!spawn(child)) return;
    sys::Sampler s;
    std::vector<ProcInfo> procs;
    CHECK(s.sample(procs));
    const ProcInfo *me = nullptr, *it = nullptr;
    for (const ProcInfo& p : procs) {
        if (p.pid == self_pid()) me = &p;
        if (p.pid == child.pid()) it = &p;
    }
    CHECK(me && it);
    if (!me || !it) return;
    CHECK(it->parent == me->pid);
    CHECK(it->name == me->name);
    // A linux binary with capabilities, as this test is on ci, hides its path.
    CHECK(it->app.empty() || it->app == me->app);
    CHECK(me->age_ms >= it->age_ms);
}

void test_replace_file() {
    const std::filesystem::path p = std::filesystem::temp_directory_path() /
                                    ("cpulytics-test-" + std::to_string(self_pid()) + ".txt");
    std::filesystem::path tmp = p;
    tmp += ".tmp";
    const auto content = [&p] {
        std::ifstream in(p);
        std::string s;
        std::getline(in, s);
        return s;
    };
    CHECK(replace_file(p, "first\n") && content() == "first");
    CHECK(replace_file(p, "second\n") && content() == "second");
    CHECK(!std::filesystem::exists(tmp));
    CHECK(!replace_file(p / "no" / "such" / "folder", "x"));
    std::filesystem::remove(p);
}

#ifdef _WIN32
void test_priority_ladder() {
    CHECK(sys::class_for_step(NORMAL_PRIORITY_CLASS, 1) == BELOW_NORMAL_PRIORITY_CLASS);
    CHECK(sys::class_for_step(NORMAL_PRIORITY_CLASS, 2) == IDLE_PRIORITY_CLASS);
    CHECK(sys::class_for_step(NORMAL_PRIORITY_CLASS, 9) == IDLE_PRIORITY_CLASS);
    CHECK(sys::class_for_step(BELOW_NORMAL_PRIORITY_CLASS, 1) == IDLE_PRIORITY_CLASS);
    CHECK(sys::class_for_step(HIGH_PRIORITY_CLASS, 1) == ABOVE_NORMAL_PRIORITY_CLASS);
    CHECK(sys::class_for_step(NORMAL_PRIORITY_CLASS, 0) == NORMAL_PRIORITY_CLASS);
    CHECK(!sys::apply_step(GetCurrentProcessId(), REALTIME_PRIORITY_CLASS, 1));
    CHECK(sys::priority_class(GetCurrentProcessId()) != 0);
    CHECK(sys::apply_step(0xFFFFFF00u, NORMAL_PRIORITY_CLASS, 1) == false);  // no such process
}
#endif

// The same rules on every system, in terms of the opaque level: step 0 is the
// original, the ladder ends somewhere, and a missing process cannot be changed.
void test_level_ladder_everywhere() {
    const uint32_t orig = sys::priority_class(self_pid());
    CHECK(orig != 0);
    CHECK(sys::class_for_step(orig, 0) == orig);
    CHECK(sys::class_for_step(orig, 2) == sys::class_for_step(orig, 9));
    CHECK(std::wstring(sys::class_name(sys::class_for_step(orig, 1))) != L"unknown");
    CHECK(!sys::apply_step(0x7FFFFF00u, orig, 1));
}

#ifdef _WIN32
// The icon is linked in as resource 1, which is what both the tray and explorer
// read; a build that forgot the resource script would still run, only iconless.
void test_icon_resource_is_linked() {
    HMODULE self = GetModuleHandleW(nullptr);
    for (int size : {16, 24, 32, 48, 64, 128, 256}) {
        HICON h = (HICON)LoadImageW(self, MAKEINTRESOURCEW(1), IMAGE_ICON, size, size, LR_DEFAULTCOLOR);
        if (!h) {
            std::printf("FAIL icon resource missing at %d px\n", size);
            ++g_failed;
            continue;
        }
        ICONINFO info{};
        CHECK(GetIconInfo(h, &info));
        if (info.hbmColor) DeleteObject(info.hbmColor);
        if (info.hbmMask) DeleteObject(info.hbmMask);
        DestroyIcon(h);
    }
}

#endif

// A missing row in the string table would silently fall back to nothing, so every
// id is checked in every language.
void test_every_string_is_translated() {
    for (const wchar_t* const* code = language_codes(); *code; ++code) {
        set_language(*code);
        for (int id = 0; id < S_COUNT; ++id) {
            const wchar_t* s = tr((Str)id);
            if (!s || !*s) {
                std::printf("FAIL empty string id %d for language %ls\n", id, *code);
                ++g_failed;
            }
        }
    }
    set_language(L"ar");
    CHECK(rtl());
    set_language(L"en");
    CHECK(!rtl());
    set_language(L"nonsense");  // unknown codes fall back to english
    CHECK(std::wstring(tr(S_SAVE)) == L"Save");

    // The table is a plain array in the order of the enum, so adding an id in the
    // middle without adding its row would shift every string after it. These
    // anchors are spread over the table to catch that.
    set_language(L"en");
    CHECK(std::wstring(tr(S_MENU_EXIT)) == L"Exit");
    CHECK(std::wstring(tr(S_L_ENABLED)) == L"Manage priorities");
    CHECK(std::wstring(tr(S_L_ECO)) == L"Efficiency mode");
    CHECK(std::wstring(tr(S_ALREADY_RUNNING)) == L"cpulytics is already running");
    CHECK(std::wstring(tr(S_L_AUTOSTART)) == L"Start with Windows");
    CHECK(std::wstring(tr(S_ABOUT)) == L"About");
    CHECK(std::wstring(tr(S_THEME)) == L"Theme");
    CHECK(std::wstring(tr(S_MENU_SETCAP)) == L"Allow restoring priorities...");
}

#ifdef _WIN32
// EcoQoS is a windows 11 / 10 21H1 feature; on anything older it simply cannot be
// set, and that must not be reported as a working one.
void test_eco_qos_round_trip() {
    const uint32_t self = GetCurrentProcessId();
    const bool supported = sys::set_eco_qos(self, true);
    if (!supported) {
        std::printf("note: EcoQoS not available on this windows, skipping\n");
        return;
    }
    CHECK(sys::eco_qos(self));
    CHECK(sys::set_eco_qos(self, false));
    CHECK(!sys::eco_qos(self));

    // A demotion with eco on sets both, a restore clears both.
    CHECK(sys::apply_step(self, NORMAL_PRIORITY_CLASS, 1, true));
    CHECK(sys::priority_class(self) == BELOW_NORMAL_PRIORITY_CLASS);
    CHECK(sys::eco_qos(self));
    CHECK(sys::apply_step(self, NORMAL_PRIORITY_CLASS, 0, true));
    CHECK(sys::priority_class(self) == NORMAL_PRIORITY_CLASS);
    CHECK(!sys::eco_qos(self));
}
#endif

// A hybrid cpu reports more than one efficiency class; a homogeneous one reports
// the same class for every core. Either answer is fine, an exception is not.
void test_efficiency_core_detection() {
    const bool hybrid = sys::has_efficiency_cores();
    CHECK(hybrid == sys::has_efficiency_cores());  // cached, and stable
    std::printf("note: efficiency cores %s on this machine\n", hybrid ? "found" : "not found");
}

#ifdef _WIN32
void test_theme_palette_and_dpi() {
    theme::init_process();  // must be safe to call even where uxtheme has no dark mode
    const auto& p = theme::palette();
    CHECK(p.window != p.text);   // a palette that cannot be read is useless
    CHECK(p.surface != p.text);
    CHECK(theme::window_brush() != nullptr);
    CHECK(theme::surface_brush() != nullptr);
    CHECK(theme::dpi_of(nullptr) >= 96);

    // The mode overrides the system setting, and anything unknown means system.
    const bool system_says = (theme::set_mode(L"system"), theme::dark());
    theme::set_mode(L"dark");
    CHECK(theme::dark());
    CHECK(theme::palette().window != theme::palette().text);
    theme::set_mode(L"light");
    CHECK(!theme::dark());
    theme::set_mode(L"nonsense");
    CHECK(theme::dark() == system_says);
    theme::set_mode(L"system");

    // Nothing here may crash on a window that is not themed at all.
    HWND w = CreateWindowExW(0, L"STATIC", L"x", WS_POPUP, 0, 0, 10, 10, nullptr, nullptr, nullptr, nullptr);
    CHECK(w != nullptr);
    if (w) {
        theme::apply_window(w);
        theme::apply_control(w, true);
        CHECK(theme::dpi_of(w) >= 96);
        DestroyWindow(w);
    }
}

#endif

// The real autostart place (Run key, XDG autostart, LaunchAgents), but under a
// name of our own, so a real autostart entry is never touched by the test.
void test_autostart_round_trip() {
    const wchar_t* name = L"cpulytics-test";
    CHECK(!sys::autostart_enabled(name));

    CHECK(sys::set_autostart(true, name));
    CHECK(sys::autostart_enabled(name));
    CHECK(sys::set_autostart(true, name));  // writing it twice is a no-op

    CHECK(sys::set_autostart(false, name));
    CHECK(!sys::autostart_enabled(name));
    CHECK(sys::set_autostart(false, name));  // removing a missing entry is not a failure

#ifdef _WIN32
    wchar_t left[512] = {};
    DWORD size = sizeof(left);
    CHECK(RegGetValueW(HKEY_CURRENT_USER, L"Software\\Microsoft\\Windows\\CurrentVersion\\Run", name,
                       RRF_RT_REG_SZ, nullptr, left, &size) != ERROR_SUCCESS);
#endif
}

void test_hog_is_demoted_then_restored() {
    Child child;
    if (!spawn(child)) {
        std::printf("FAIL could not start the burner child\n");
        ++g_failed;
        return;
    }
    const uint32_t pid = child.pid();
    const uint32_t orig = sys::priority_class(pid);
    CHECK(orig != 0);

    Config cfg = test_config();
    Engine eng(cfg);
    sys::Sampler sampler;

    CHECK(pump(eng, sampler, cfg, kBurnSeconds + 10, pid, ActionKind::Demote));
    CHECK(sys::priority_class(pid) == sys::class_for_step(orig, 1));
    CHECK(eng.modified().size() >= 1);

    // Linux without CAP_SYS_NICE can lower a priority but never raise it again,
    // which is exactly why the app itself refuses to demote there.
    if (!sys::can_restore()) {
        std::printf("note: no right to restore a priority here, the restore half is skipped\n");
        child.kill();
        eng.forget_all();
        return;
    }

    // The child stops burning by itself; the window average decays and the
    // priority has to come back on its own.
    CHECK(pump(eng, sampler, cfg, kBurnSeconds + 25, pid, ActionKind::Restore));
    CHECK(sys::priority_class(pid) == orig);
    for (const Held& h : eng.modified()) CHECK(h.pid != pid);  // the child is not held any more
    restore_everything(eng);
}

void test_exited_process_leaves_no_trace() {
    Child child;
    if (!spawn(child)) return;
    const uint32_t pid = child.pid();

    Config cfg = test_config();
    Engine eng(cfg);
    sys::Sampler sampler;
    std::vector<ProcInfo> procs;
    sampler.sample(procs);
    eng.update(now_ms(), procs, 0);

    child.kill();
    sleep_ms(300);

    sampler.sample(procs);
    eng.update(now_ms(), procs, 0);
    bool still_there = false;
    for (const Usage& u : eng.top(4096))
        if (u.pid == pid) still_there = true;
    // Other processes come and go meanwhile, so only the child is asserted on.
    CHECK(!still_there);
    restore_everything(eng);
}

}  // namespace

int main(int argc, char** argv) {
    for (int i = 1; i < argc; ++i) {
        if (std::string(argv[i]) == "--burn") {
            burn();
            return 0;
        }
    }

    test_sampler_sees_this_process();
    test_machine_load_is_read();
    test_child_is_seen_as_part_of_the_program();
    test_replace_file();
    test_level_ladder_everywhere();
    test_every_string_is_translated();
    test_efficiency_core_detection();
    test_autostart_round_trip();
#ifdef _WIN32
    test_priority_ladder();
    test_icon_resource_is_linked();
    test_eco_qos_round_trip();
    test_theme_palette_and_dpi();
#endif
    test_hog_is_demoted_then_restored();
    test_exited_process_leaves_no_trace();

    std::printf(g_failed ? "integration tests: %d failure(s)\n" : "integration tests: ok\n", g_failed);
    return g_failed ? 1 : 0;
}
