#include "fields.h"

#include <cwchar>

#include "sysinfo.h"
#include "util.h"

namespace cpulytics {

std::vector<Field> fields_of(Config& c) {
    std::vector<Field> v = {
        {S_L_ENABLED, S_H_ENABLED, Kind::Bool, &c.enabled, nullptr, nullptr},
        {S_L_AUTOSTART, S_H_AUTOSTART, Kind::Bool, &c.autostart, nullptr, nullptr},
        {S_L_INTERVAL, S_H_INTERVAL, Kind::Int, &c.sample_interval_ms, L"250 - 60000", L"2000"},
        {S_L_WINDOW, S_H_WINDOW, Kind::Int, &c.window_seconds, L"30 - 7200", L"600"},
        {S_L_MINHIST, S_H_MINHIST, Kind::Int, &c.min_history_seconds, L"5 - 7200", L"120"},
        {S_L_DEMOTE, S_H_DEMOTE, Kind::Real, &c.demote_percent, L"1 - 100", L"20"},
        {S_L_RESTORE, S_H_RESTORE, Kind::Real, &c.restore_percent, L"0 - 99.5", L"8"},
        {S_L_LOAD, S_H_LOAD, Kind::Real, &c.min_load_percent, L"0 - 100", L"50"},
        {S_L_GRACE, S_H_GRACE, Kind::Int, &c.startup_grace_seconds, L"0 - 3600", L"60"},
        {S_L_COOLDOWN, S_H_COOLDOWN, Kind::Int, &c.action_cooldown_seconds, L"1 - 3600", L"60"},
        {S_L_CALM, S_H_CALM, Kind::Int, &c.restore_after_seconds, L"1 - 7200", L"120"},
        {S_L_STEPS, S_H_STEPS, Kind::Int, &c.max_steps, L"0 - 2", L"2"},
        {S_L_SYSSTEPS, S_H_SYSSTEPS, Kind::Int, &c.system_max_steps, L"0 - 2", L"1"},
        {S_L_FSSTEPS, S_H_FSSTEPS, Kind::Int, &c.fullscreen_max_steps, L"0 - 2", L"0"},
        {S_L_FOREGROUND, S_H_FOREGROUND, Kind::Bool, &c.protect_foreground, nullptr, nullptr},
        {S_L_NOTIFY, S_H_NOTIFY, Kind::Bool, &c.notifications, nullptr, nullptr},
        {S_L_RESTORE_EXIT, S_H_RESTORE_EXIT, Kind::Bool, &c.restore_on_exit, nullptr, nullptr},
        {S_L_LOG, S_H_LOG, Kind::Bool, &c.log_enabled, nullptr, nullptr},
        {S_L_TRACKED, S_H_TRACKED, Kind::Int, &c.max_tracked, L"64 - 65536", L"2048"},
        {S_L_LOGSIZE, S_H_LOGSIZE, Kind::Int, &c.log_max_kb, L"16 - 65536", L"512"},
        {S_L_WHITELIST, S_H_WHITELIST, Kind::Text, &c.whitelist, nullptr, nullptr},
    };
#ifdef _WIN32
    // EcoQoS can only move work to efficient cores where there are any. Other
    // systems have no such flag, so there the row does not exist at all.
    v.insert(v.begin() + 14, Field{S_L_ECO, S_H_ECO, Kind::Bool, &c.eco_qos, nullptr, nullptr,
                                   sys::has_efficiency_cores(), S_H_ECO_NO_CORES});
#endif
    return v;
}

std::wstring field_text(const Field& f) {
    switch (f.kind) {
        case Kind::Int: return std::to_wstring(*(int*)f.ptr);
        case Kind::Real: {
            // Rounded to tenths as a whole, so 7.96 reads 8.0 and not 7.10.
            const int tenths = (int)(*(double*)f.ptr * 10.0 + 0.5);
            return std::to_wstring(tenths / 10) + L"." + std::to_wstring(tenths % 10);
        }
        case Kind::Bool: return *(bool*)f.ptr ? L"1" : L"0";
        case Kind::Text: {
            const auto& list = *(std::vector<std::wstring>*)f.ptr;
            std::wstring s;
            for (size_t i = 0; i < list.size(); ++i) {
                if (i) s += L", ";
                s += list[i];
            }
            return s;
        }
    }
    return L"";
}

void set_field_text(const Field& f, const std::wstring& v) {
    wchar_t* end = nullptr;
    switch (f.kind) {
        case Kind::Int: {
            const long n = std::wcstol(v.c_str(), &end, 10);
            if (end != v.c_str()) *(int*)f.ptr = (int)n;
            break;
        }
        case Kind::Real: {
            const double d = std::wcstod(v.c_str(), &end);
            if (end != v.c_str()) *(double*)f.ptr = d;
            break;
        }
        case Kind::Bool: *(bool*)f.ptr = v == L"1"; break;
        case Kind::Text: {
            auto& list = *(std::vector<std::wstring>*)f.ptr;
            list.clear();
            size_t start = 0;
            while (start <= v.size()) {
                size_t comma = v.find(L',', start);
                if (comma == std::wstring::npos) comma = v.size();
                const std::wstring item = v.substr(start, comma - start);
                const size_t a = item.find_first_not_of(L" \t");
                const size_t b = item.find_last_not_of(L" \t");
                if (a != std::wstring::npos) list.push_back(lower(item.substr(a, b - a + 1)));
                start = comma + 1;
            }
            break;
        }
    }
}

std::wstring field_tip(const Field& f) {
    std::wstring tip = tr(f.hint);
    if (f.range)
        tip += std::wstring(L"\n") + tr(S_RANGE) + L": " + f.range + L"    " + tr(S_DEFAULT) + L": " + f.fallback;
    return tip;
}

void reset_to_defaults(Config& c) {
    Config d;
    d.enabled = c.enabled;
    d.language = c.language;
    d.theme = c.theme;
    c = d;
}

}  // namespace cpulytics
