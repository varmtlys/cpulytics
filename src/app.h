#pragma once

#include <cstdint>
#include <filesystem>
#include <fstream>
#include <memory>
#include <string>
#include <vector>

#include "config.h"
#include "engine.h"
#include "sysinfo.h"

namespace cpulytics {

// Append only log with a hard size cap: it can never fill the disk of a machine
// that runs the app for months.
class Log {
public:
    void configure(bool on, int max_kb);
    void write(const std::wstring& line);

private:
    bool on_ = true;
    uint64_t max_bytes_ = 512 * 1024;
    uint64_t written_ = 0;
    std::ofstream out_;
};

// Everything the tray app does that is not the tray itself: sampling, deciding,
// applying, logging, and remembering what is held so a crash can be undone. Each
// system wraps it in its own tray icon, menu and settings window (tray_*.cpp).
class Core {
public:
    struct Notice {
        std::wstring title, text;
    };

    // Loads the settings and puts back whatever a killed previous run was holding.
    void init();
    // Restores on the way out when restore_on_exit says so.
    void shutdown();

    // One sample. True when a notification should be shown, with its text.
    bool tick(Notice& notice);

    void restore_all();
    void set_enabled(bool on);  // the tray menu toggle, written to the file
    // New settings from the window or the file. The caller then re-arms its timer
    // with config().sample_interval_ms and re-applies the theme.
    void apply(const Config& cfg);
    void reload() { apply(Config::load()); }

    const Config& config() const { return cfg_; }
    std::wstring header() const;             // "cpulytics v0.8 (administrator)"
    std::wstring tip() const;                // tooltip / indicator title
    std::vector<std::wstring> rows(size_t n) const;  // the busiest processes, for the menu

    static std::filesystem::path dir();
    static std::filesystem::path log_path();
    void log(const std::wstring& line) { log_.write(line); }

private:
    Config effective(const Config& c) const;
    void apply_action(const Action& a, std::wstring& summary, int& count);
    void save_state();
    void recover_state();

    Config cfg_;
    std::unique_ptr<Engine> engine_;
    sys::Sampler sampler_;
    std::vector<ProcInfo> procs_;
    Log log_;
};

}  // namespace cpulytics
