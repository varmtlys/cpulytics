// Linux: the process table comes from /proc, priorities are nice values, the
// foreground window comes from the X server (Xwayland included), autostart is an
// XDG .desktop file.
#include "sysinfo.h"

#include <X11/Xatom.h>
#include <X11/Xlib.h>
#include <dirent.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <unistd.h>

#include <algorithm>
#include <array>
#include <cerrno>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <string>

#include "util.h"

namespace cpulytics {
namespace sys {
namespace {

// Nothing that keeps the session, the display or the sound alive is touched.
const char* const kCritical[] = {
    "systemd", "init", "kthreadd", "Xorg", "Xwayland", "gnome-shell", "kwin_x11", "kwin_wayland",
    "plasmashell", "mutter", "sway", "Hyprland", "weston", "pipewire", "pipewire-pulse", "wireplumber",
    "pulseaudio", "dbus-daemon", "dbus-broker", "gdm", "gdm3", "sddm", "lightdm", "cinnamon",
    "xfwm4", "marco", "kwin", "gnome-session-b", "systemd-logind", "systemd-journal", "systemd-udevd",
};

bool is_critical(const std::string& comm) {
    for (const char* c : kCritical)
        if (comm == c) return true;
    return false;
}

std::string read_file(const char* path) {
    std::ifstream in(path);
    std::stringstream ss;
    ss << in.rdbuf();
    return ss.str();
}

// Encoding of a level: nice + 100, so that nice -20 .. 19 is 80 .. 119 and 0 is
// left free to mean "unreadable". The steps are nice 10 and nice 19, the same
// idea as below normal and idle on windows.
constexpr int kBias = 100;
int nice_of(uint32_t level) { return (int)level - kBias; }
uint32_t level_of(int nice) { return (uint32_t)(nice + kBias); }

int g_errno = 0;

// nice is per thread on linux: setpriority on a pid moves only its main thread.
// Every thread is set, and threads created later inherit from whichever thread
// creates them, which after this is a lowered one.
bool set_nice_all_threads(uint32_t pid, int nice) {
    const std::string dir = "/proc/" + std::to_string(pid) + "/task";
    DIR* d = opendir(dir.c_str());
    if (!d) {
        g_errno = errno;
        return false;
    }
    bool main_ok = false;
    while (dirent* e = readdir(d)) {
        char* end = nullptr;
        const long tid = std::strtol(e->d_name, &end, 10);
        if (!end || *end || tid <= 0) continue;
        if (setpriority(PRIO_PROCESS, (id_t)tid, nice) == 0) {
            if ((uint32_t)tid == pid) main_ok = true;
        } else if ((uint32_t)tid == pid) {
            g_errno = errno;
        }
    }
    closedir(d);
    return main_ok;
}

}  // namespace

bool Sampler::sample(std::vector<ProcInfo>& out) {
    out.clear();
    static const long hz = sysconf(_SC_CLK_TCK) > 0 ? sysconf(_SC_CLK_TCK) : 100;
    const uint32_t self = (uint32_t)getpid();
    const uid_t me = getuid();

    // Start times count from boot, so the boot id is mixed in: a pid in the state
    // file then cannot match a process of an earlier boot. The btime of /proc/stat
    // would not do, it moves whenever the clock is adjusted and every process
    // would look like a new one.
    static const uint64_t boot = std::hash<std::string>{}(read_file("/proc/sys/kernel/random/boot_id"));
    double uptime = 0;
    {
        std::istringstream up(read_file("/proc/uptime"));
        up >> uptime;
    }

    DIR* d = opendir("/proc");
    if (!d) return false;
    while (dirent* e = readdir(d)) {
        char* end = nullptr;
        const long pid = std::strtol(e->d_name, &end, 10);
        if (!end || *end || pid <= 0) continue;

        const std::string base = std::string("/proc/") + e->d_name;
        const std::string stat = read_file((base + "/stat").c_str());
        // The name sits in parentheses and may itself contain spaces and ')'.
        const size_t open = stat.find('('), close = stat.rfind(')');
        if (open == std::string::npos || close == std::string::npos || close < open) continue;
        const std::string comm = stat.substr(open + 1, close - open - 1);

        std::istringstream rest(stat.substr(close + 2));
        std::string f[40];
        for (auto& x : f) rest >> x;
        // f[0] is field 3 of proc(5): state, ppid, ... utime is 14, stime 15,
        // starttime 22, policy 41.
        const uint64_t utime = std::strtoull(f[11].c_str(), nullptr, 10);
        const uint64_t stime = std::strtoull(f[12].c_str(), nullptr, 10);
        const uint64_t start = std::strtoull(f[19].c_str(), nullptr, 10);
        const long ppid = std::strtol(f[1].c_str(), nullptr, 10);
        const int policy = (int)std::strtol(f[38].c_str(), nullptr, 10);

        struct stat sb {};
        const bool owned = ::stat(base.c_str(), &sb) == 0;

        ProcInfo pi;
        pi.pid = (uint32_t)pid;
        pi.parent = ppid > 0 ? (uint32_t)ppid : 0;
        // Browsers rename their children ("Isolated Web Co"), the binary stays the same.
        std::error_code ec;
        pi.app = widen(std::filesystem::read_symlink(base + "/exe", ec).string());
        pi.name = widen(comm);
        pi.cpu_time = (utime + stime) * 10000000ull / (uint64_t)hz;  // 100 ns ticks, as on windows
        pi.create_time = boot ^ start;  // only ever compared for equality
        const double started = (double)start / (double)hz;
        pi.age_ms = uptime > started ? (uint64_t)((uptime - started) * 1000.0) : 0;
        // Kernel threads, the first process, ourselves, the display and sound
        // stack, and anything already scheduled as realtime (FIFO or RR).
        pi.critical = pi.pid == self || pid <= 2 || ppid == 2 || is_critical(comm) || policy == 1 || policy == 2;
        // What a system account runs is the linux counterpart of a service.
        pi.system = owned && sb.st_uid != me && sb.st_uid < 1000;
        out.push_back(std::move(pi));
    }
    closedir(d);
    return !out.empty();
}

CpuTimes cpu_times() {
    std::istringstream st(read_file("/proc/stat"));
    std::string label;
    // user nice system idle iowait irq softirq steal; guest time is part of user.
    uint64_t v[8] = {};
    if (!(st >> label) || label != "cpu") return {};
    CpuTimes c;
    for (int i = 0; i < 8 && st >> v[i]; ++i) c.total += v[i];
    c.busy = c.total - v[3] - v[4];
    return c;
}

namespace {

// One connection for the lifetime of the app; a missing X server (a pure
// wayland session, a headless box) is remembered instead of retried every tick.
Display* g_dpy = nullptr;
XErrorHandler g_prev_handler = nullptr;

// A window can close between asking for it and asking about it; the default
// handler would end the whole app over that. Errors on the connection of the
// toolkit still go to the toolkit's own handler.
int ignore_our_errors(Display* dpy, XErrorEvent* e) {
    if (dpy == g_dpy || !g_prev_handler) return 0;
    return g_prev_handler(dpy, e);
}

Display* display() {
    static const bool opened = [] {
        if (!std::getenv("DISPLAY")) return false;
        g_dpy = XOpenDisplay(nullptr);
        if (g_dpy) g_prev_handler = XSetErrorHandler(ignore_our_errors);
        return g_dpy != nullptr;
    }();
    return opened ? g_dpy : nullptr;
}

Window active_window(Display* dpy) {
    const Atom prop = XInternAtom(dpy, "_NET_ACTIVE_WINDOW", True);
    if (prop == None) return 0;
    Atom type;
    int format;
    unsigned long n = 0, left = 0;
    unsigned char* data = nullptr;
    Window w = 0;
    if (XGetWindowProperty(dpy, DefaultRootWindow(dpy), prop, 0, 1, False, XA_WINDOW, &type, &format, &n, &left,
                           &data) == Success &&
        data && n)
        w = *(Window*)data;
    if (data) XFree(data);
    return w;
}

uint32_t pid_of(Display* dpy, Window w) {
    const Atom prop = XInternAtom(dpy, "_NET_WM_PID", True);
    if (!w || prop == None) return 0;
    Atom type;
    int format;
    unsigned long n = 0, left = 0;
    unsigned char* data = nullptr;
    uint32_t pid = 0;
    if (XGetWindowProperty(dpy, w, prop, 0, 1, False, XA_CARDINAL, &type, &format, &n, &left, &data) == Success &&
        data && n)
        pid = (uint32_t) * (unsigned long*)data;
    if (data) XFree(data);
    return pid;
}

bool is_fullscreen(Display* dpy, Window w) {
    const Atom state = XInternAtom(dpy, "_NET_WM_STATE", True);
    const Atom full = XInternAtom(dpy, "_NET_WM_STATE_FULLSCREEN", True);
    if (!w || state == None || full == None) return false;
    Atom type;
    int format;
    unsigned long n = 0, left = 0;
    unsigned char* data = nullptr;
    bool yes = false;
    if (XGetWindowProperty(dpy, w, state, 0, 64, False, XA_ATOM, &type, &format, &n, &left, &data) == Success && data)
        for (unsigned long i = 0; i < n; ++i)
            if (((Atom*)data)[i] == full) yes = true;
    if (data) XFree(data);
    return yes;
}

}  // namespace

// X11 only: a native wayland window has no portable way to be asked
// for, so there the foreground protection and the fullscreen immunity see nothing.
uint32_t foreground_pid() {
    Display* dpy = display();
    return dpy ? pid_of(dpy, active_window(dpy)) : 0;
}

uint32_t fullscreen_pid() {
    Display* dpy = display();
    if (!dpy) return 0;
    const Window w = active_window(dpy);
    return is_fullscreen(dpy, w) ? pid_of(dpy, w) : 0;
}

bool has_efficiency_cores() { return false; }

namespace {

std::filesystem::path autostart_file(const wchar_t* name) {
    const char* xdg = std::getenv("XDG_CONFIG_HOME");
    const char* home = std::getenv("HOME");
    const std::filesystem::path base = xdg && *xdg == '/' ? std::filesystem::path(xdg)
                                                          : std::filesystem::path(home ? home : ".") / ".config";
    return base / "autostart" / (narrow(name) + ".desktop");
}

std::string exe_path() {
    std::error_code ec;
    return std::filesystem::read_symlink("/proc/self/exe", ec).string();
}

std::string desktop_entry() {
    return "[Desktop Entry]\nType=Application\nName=cpulytics\nComment=CPU priority redistributor\nExec=\"" +
           exe_path() + "\"\nTerminal=false\nX-GNOME-Autostart-enabled=true\n";
}

}  // namespace

bool autostart_enabled(const wchar_t* name) {
    std::ifstream in(autostart_file(name));
    if (!in) return false;
    std::stringstream ss;
    ss << in.rdbuf();
    // An entry pointing at another copy of the binary is not autostart for this one.
    return ss.str() == desktop_entry();
}

bool set_autostart(bool on, const wchar_t* name) {
    if (on == autostart_enabled(name)) return true;
    const std::filesystem::path f = autostart_file(name);
    std::error_code ec;
    if (!on) {
        std::filesystem::remove(f, ec);
        return !ec;
    }
    std::filesystem::create_directories(f.parent_path(), ec);
    std::ofstream out(f, std::ios::trunc);
    out << desktop_entry();
    return out.good();
}

bool is_elevated() { return geteuid() == 0; }

// Raising a priority back needs CAP_SYS_NICE (sudo setcap cap_sys_nice+ep on the
// binary), root, or an RLIMIT_NICE that reaches nice 0, which some distributions
// grant through limits.conf.
bool can_restore() {
    static const bool ok = [] {
        if (geteuid() == 0) return true;
        rlimit rl{};
        if (getrlimit(RLIMIT_NICE, &rl) == 0 && (rl.rlim_cur == RLIM_INFINITY || rl.rlim_cur >= 20)) return true;
        std::istringstream st(read_file("/proc/self/status"));
        std::string line;
        while (std::getline(st, line)) {
            if (line.rfind("CapEff:", 0) != 0) continue;
            const unsigned long long caps = std::strtoull(line.c_str() + 7, nullptr, 16);
            return ((caps >> 23) & 1) != 0;  // CAP_SYS_NICE
        }
        return false;
    }();
    return ok;
}

bool last_denied() { return g_errno == EPERM || g_errno == EACCES; }

uint32_t priority_class(uint32_t pid) {
    errno = 0;
    const int n = getpriority(PRIO_PROCESS, (id_t)pid);
    if (n == -1 && errno) return 0;  // -1 is also a valid nice value
    return level_of(n);
}

uint32_t class_for_step(uint32_t orig, int step) {
    if (step <= 0) return orig;
    // Never raise: a process that already runs nicer than the target stays there.
    return level_of(std::max(nice_of(orig), step == 1 ? 10 : 19));
}

bool apply_step(uint32_t pid, uint32_t orig, int step, bool) {
    g_errno = 0;
    if (!orig) return false;
    return set_nice_all_threads(pid, nice_of(class_for_step(orig, step)));
}

bool set_eco_qos(uint32_t, bool) { return false; }
bool eco_qos(uint32_t) { return false; }

const wchar_t* class_name(uint32_t level) {
    // One string per nice value, built once: the caller may hold two at a time.
    static const std::array<std::wstring, 40> names = [] {
        std::array<std::wstring, 40> n;
        for (int i = 0; i < 40; ++i) n[i] = L"nice " + std::to_wstring(i - 20);
        return n;
    }();
    const int n = nice_of(level);
    return n < -20 || n > 19 ? L"unknown" : names[n + 20].c_str();
}

}  // namespace sys
}  // namespace cpulytics
