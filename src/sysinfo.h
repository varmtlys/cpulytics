#pragma once

#include <cstdint>
#include <vector>

#include "engine.h"

// Everything that talks to the operating system, one implementation per system:
// sysinfo_win.cpp, sysinfo_linux.cpp, sysinfo_mac.cpp. The engine never sees any
// of it, it only gets ProcInfo rows and returns decisions.
namespace cpulytics {
namespace sys {

// Reads the whole process table in one pass: NtQuerySystemInformation on windows,
// /proc on linux, libproc on macos. No handle is kept open between samples.
class Sampler {
public:
    bool sample(std::vector<ProcInfo>& out);

private:
    std::vector<char> buf_;
};

// Processor time of the whole machine since boot, zeros when it cannot be read.
CpuTimes cpu_times();

uint32_t foreground_pid();

// Pid of the app whose window covers a whole monitor (a fullscreen game or player),
// 0 when the foreground window is an ordinary one or belongs to the shell.
uint32_t fullscreen_pid();

// True when the cpu has efficiency cores and the system lets a process be marked
// low power (EcoQoS). Windows only: elsewhere the setting is not offered.
bool has_efficiency_cores();

// Starts the app at logon for this user: the HKCU Run key, an XDG autostart entry,
// a LaunchAgent. The name is a parameter so the tests can use one of their own.
bool set_autostart(bool on, const wchar_t* name = L"cpulytics");
bool autostart_enabled(const wchar_t* name = L"cpulytics");

// Running as administrator / root.
bool is_elevated();

// Whether a demotion can be undone. Windows lets a user raise his own processes
// back; linux only with CAP_SYS_NICE (or a generous RLIMIT_NICE), so without it
// the app must not demote anything it could never give back.
bool can_restore();

// The last apply_step failed for lack of rights rather than a vanished process.
bool last_denied();

// Opaque priority level of a process, 0 when it is gone or out of reach: a
// priority class on windows, the nice value on linux, the darwin background flag
// on macos. Only this file knows how to read it.
uint32_t priority_class(uint32_t pid);

// Applies step levels of demotion below orig_class. step 0 restores orig_class.
// With eco, a demoted process is also marked as low power (EcoQoS, windows only).
// Returns false when the process cannot or must not be touched.
bool apply_step(uint32_t pid, uint32_t orig_class, int step, bool eco = false);

// EcoQoS on its own. False where it does not exist.
bool set_eco_qos(uint32_t pid, bool on);
bool eco_qos(uint32_t pid);

// Level this many steps below the original, and its name for logs and menus.
uint32_t class_for_step(uint32_t orig_class, int step);
const wchar_t* class_name(uint32_t cls);

}  // namespace sys
}  // namespace cpulytics
