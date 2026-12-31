// macOS: the process table comes from libproc, a demotion is the darwin
// background policy (lower cpu priority, throttled disk and network, efficiency
// cores on apple silicon), the foreground window comes from the window server,
// autostart is a LaunchAgent.
#include "sysinfo.h"

#include <CoreGraphics/CoreGraphics.h>
#include <libproc.h>
#include <mach-o/dyld.h>
#include <mach/mach_host.h>
#include <mach/mach_init.h>
#include <mach/mach_time.h>
#include <sys/proc_info.h>
#include <sys/resource.h>
#include <sys/time.h>
#include <unistd.h>

#include <cerrno>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <string>

#include "util.h"

namespace cpulytics {
namespace sys {
namespace {

// What keeps the session, the display and the sound alive. Most of these belong
// to root and are out of reach anyway; the list is for the day we run as root.
const char* const kCritical[] = {
    "kernel_task", "launchd", "WindowServer", "loginwindow", "coreaudiod", "hidd", "powerd", "configd",
    "logd", "notifyd", "opendirectoryd", "securityd", "mds", "Dock", "SystemUIServer", "Finder",
};

bool is_critical(const std::string& name) {
    for (const char* c : kCritical)
        if (name == c) return true;
    return false;
}

// Levels: 1 = normal, 2 = background. 0 stays free to mean "unreadable".
constexpr uint32_t kNormal = 1;
constexpr uint32_t kBackground = 2;

int g_errno = 0;

}  // namespace

bool Sampler::sample(std::vector<ProcInfo>& out) {
    out.clear();
    // Task times are mach absolute units: nanoseconds on intel, 125/3 ns on arm.
    static mach_timebase_info_data_t tb = [] {
        mach_timebase_info_data_t t{};
        mach_timebase_info(&t);
        return t;
    }();

    const int n = proc_listallpids(nullptr, 0);
    if (n <= 0) return false;
    std::vector<pid_t> pids((size_t)n + 64);
    const int got = proc_listallpids(pids.data(), (int)(pids.size() * sizeof(pid_t)));
    if (got <= 0) return false;

    timeval now{};
    gettimeofday(&now, nullptr);
    const uint64_t now_us = (uint64_t)now.tv_sec * 1000000ull + (uint64_t)now.tv_usec;
    const pid_t self = getpid();
    const uid_t me = getuid();

    for (int i = 0; i < got; ++i) {
        const pid_t pid = pids[(size_t)i];
        if (pid <= 0) continue;
        proc_taskallinfo info{};
        // Fails for processes of other users unless we are root: those are out
        // of reach for a priority change as well, so they are simply not seen.
        if (proc_pidinfo(pid, PROC_PIDTASKALLINFO, 0, &info, sizeof(info)) != (int)sizeof(info)) continue;

        char name[2 * MAXCOMLEN + 1] = {};
        if (proc_name(pid, name, sizeof(name)) <= 0) std::snprintf(name, sizeof(name), "%s", info.pbsd.pbi_comm);

        const uint64_t ns = (info.ptinfo.pti_total_user + info.ptinfo.pti_total_system) * tb.numer / tb.denom;
        const uint64_t start_us = info.pbsd.pbi_start_tvsec * 1000000ull + info.pbsd.pbi_start_tvusec;

        ProcInfo pi;
        pi.pid = (uint32_t)pid;
        pi.parent = info.pbsd.pbi_ppid;
        // Helpers have names and bundles of their own, inside the bundle of the app.
        char path[PROC_PIDPATHINFO_MAXSIZE] = {};
        if (proc_pidpath(pid, path, sizeof(path)) > 0) {
            const std::string full = path;
            const size_t app = full.find(".app/");
            pi.app = widen(app == std::string::npos ? full : full.substr(0, app));
        }
        pi.name = widen(name);
        pi.cpu_time = ns / 100;  // 100 ns ticks, as on windows
        pi.create_time = start_us;
        pi.age_ms = now_us > start_us ? (now_us - start_us) / 1000 : 0;
        pi.critical = pid == self || pid <= 1 || is_critical(name);
        // System accounts (root, _spotlight, _windowserver, ...) sit below 500.
        pi.system = info.pbsd.pbi_uid != me && info.pbsd.pbi_uid < 500;
        out.push_back(std::move(pi));
    }
    return !out.empty();
}

CpuTimes cpu_times() {
    static const host_t host = mach_host_self();  // a port, one is enough
    host_cpu_load_info_data_t info{};
    mach_msg_type_number_t count = HOST_CPU_LOAD_INFO_COUNT;
    if (host_statistics(host, HOST_CPU_LOAD_INFO, (host_info_t)&info, &count) != KERN_SUCCESS) return {};
    CpuTimes c;
    for (const natural_t t : info.cpu_ticks) c.total += t;
    c.busy = c.total - info.cpu_ticks[CPU_STATE_IDLE];
    return c;
}

namespace {

template <typename T>
bool number(CFDictionaryRef d, CFStringRef key, CFNumberType type, T& out) {
    auto v = (CFNumberRef)CFDictionaryGetValue(d, key);
    return v && CFNumberGetValue(v, type, &out);
}

// The window server lists on screen windows front to back; the first ordinary
// one (layer 0) belongs to the app the user is in. Owner pid and bounds need no
// screen recording permission, only window titles would.
bool front_window(pid_t& pid, CGRect& bounds) {
    CFArrayRef list = CGWindowListCopyWindowInfo(kCGWindowListOptionOnScreenOnly | kCGWindowListExcludeDesktopElements,
                                                 kCGNullWindowID);
    if (!list) return false;
    bool found = false;
    for (CFIndex i = 0; i < CFArrayGetCount(list) && !found; ++i) {
        auto w = (CFDictionaryRef)CFArrayGetValueAtIndex(list, i);
        int layer = -1;
        if (!number(w, kCGWindowLayer, kCFNumberIntType, layer) || layer != 0) continue;
        if (!number(w, kCGWindowOwnerPID, kCFNumberIntType, pid)) continue;
        auto b = (CFDictionaryRef)CFDictionaryGetValue(w, kCGWindowBounds);
        found = b && CGRectMakeWithDictionaryRepresentation(b, &bounds);
    }
    CFRelease(list);
    return found;
}

}  // namespace

uint32_t foreground_pid() {
    pid_t pid = 0;
    CGRect r{};
    return front_window(pid, r) ? (uint32_t)pid : 0;
}

// Fullscreen on a mac is its own space: the window covers its display exactly.
uint32_t fullscreen_pid() {
    pid_t pid = 0;
    CGRect r{};
    if (!front_window(pid, r)) return 0;
    CGDirectDisplayID ids[16];
    uint32_t count = 0;
    if (CGGetActiveDisplayList(16, ids, &count) != kCGErrorSuccess) return 0;
    for (uint32_t i = 0; i < count; ++i)
        if (CGRectEqualToRect(CGDisplayBounds(ids[i]), r)) return (uint32_t)pid;
    return 0;
}

// The background policy already moves work to the efficiency cores; there is
// no separate flag to offer.
bool has_efficiency_cores() { return false; }

namespace {

std::filesystem::path agent_file(const wchar_t* name) {
    const char* home = std::getenv("HOME");
    return std::filesystem::path(home ? home : ".") / "Library/LaunchAgents" /
           ("io.github.varmtlys." + narrow(name) + ".plist");
}

std::string exe_path() {
    char buf[4096];
    uint32_t size = sizeof(buf);
    if (_NSGetExecutablePath(buf, &size) != 0) return {};
    std::error_code ec;
    const auto p = std::filesystem::canonical(buf, ec);
    return ec ? std::string(buf) : p.string();
}

std::string escape(const std::string& s) {
    std::string o;
    for (char c : s) {
        if (c == '&') o += "&amp;";
        else if (c == '<') o += "&lt;";
        else if (c == '>') o += "&gt;";
        else o += c;
    }
    return o;
}

std::string agent_plist(const wchar_t* name) {
    return "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n"
           "<!DOCTYPE plist PUBLIC \"-//Apple//DTD PLIST 1.0//EN\" "
           "\"http://www.apple.com/DTDs/PropertyList-1.0.dtd\">\n"
           "<plist version=\"1.0\">\n<dict>\n"
           "    <key>Label</key><string>io.github.varmtlys." + escape(narrow(name)) + "</string>\n"
           "    <key>ProgramArguments</key><array><string>" + escape(exe_path()) + "</string></array>\n"
           "    <key>RunAtLoad</key><true/>\n"
           "    <key>ProcessType</key><string>Interactive</string>\n"
           "</dict>\n</plist>\n";
}

}  // namespace

bool autostart_enabled(const wchar_t* name) {
    std::ifstream in(agent_file(name));
    if (!in) return false;
    std::stringstream ss;
    ss << in.rdbuf();
    // An agent pointing at another copy of the app is not autostart for this one.
    return ss.str() == agent_plist(name);
}

// launchd reads the agents in this folder at every login, so writing the file
// is all it takes; nothing is loaded into the running session.
bool set_autostart(bool on, const wchar_t* name) {
    if (on == autostart_enabled(name)) return true;
    const std::filesystem::path f = agent_file(name);
    std::error_code ec;
    if (!on) {
        std::filesystem::remove(f, ec);
        return !ec;
    }
    std::filesystem::create_directories(f.parent_path(), ec);
    std::ofstream out(f, std::ios::trunc);
    out << agent_plist(name);
    return out.good();
}

bool is_elevated() { return geteuid() == 0; }

// The background policy can be set and cleared on our own processes without
// any right, which is why macos uses it instead of nice.
bool can_restore() { return true; }

bool last_denied() { return g_errno == EPERM || g_errno == EACCES; }

// Not getpriority(PRIO_DARWIN_PROCESS): the kernel answers that one for the
// caller, whatever pid it was asked about. The process flags tell the truth. This
// is the flag setpriority sets on another process; one that went to the background
// by itself has a flag of its own, which we neither set nor clear.
uint32_t priority_class(uint32_t pid) {
    constexpr uint32_t kExtDarwinBg = 0x10000;  // PROC_FLAG_EXT_DARWINBG, not in the public headers
    proc_bsdinfo info{};
    if (proc_pidinfo((int)pid, PROC_PIDTBSDINFO, 0, &info, sizeof(info)) != (int)sizeof(info)) return 0;
    return info.pbi_flags & kExtDarwinBg ? kBackground : kNormal;
}

uint32_t class_for_step(uint32_t orig, int step) { return step > 0 ? kBackground : orig; }

bool apply_step(uint32_t pid, uint32_t orig, int step, bool) {
    g_errno = 0;
    if (!orig) return false;
    const int v = class_for_step(orig, step) == kBackground ? PRIO_DARWIN_BG : 0;
    if (setpriority(PRIO_DARWIN_PROCESS, (id_t)pid, v) != 0) {
        g_errno = errno;
        return false;
    }
    return true;
}

bool set_eco_qos(uint32_t, bool) { return false; }
bool eco_qos(uint32_t) { return false; }

const wchar_t* class_name(uint32_t level) {
    switch (level) {
        case kNormal: return L"normal";
        case kBackground: return L"background";
        default: return L"unknown";
    }
}

}  // namespace sys
}  // namespace cpulytics
