#pragma once

#include <string>
#include <vector>

#include "config.h"
#include "i18n.h"

namespace cpulytics {

// Every settings window is built from this table instead of a layout of its own:
// one row per setting, so adding a setting is one line here and one in Config,
// and the windows of all three systems pick it up.
enum class Kind { Int, Real, Bool, Text };

struct Field {
    Str label;
    Str hint;
    Kind kind;
    void* ptr;
    const wchar_t* range = nullptr;     // shown in the tooltip, matches Config::sanitize
    const wchar_t* fallback = nullptr;  // the default value, also for the tooltip
    bool available = true;              // greyed out when the machine cannot do it
    Str unavailable = S_COUNT;          // why, in place of the hint
};

std::vector<Field> fields_of(Config& c);

// The value as the edit box shows it, and back. Unparsable text keeps the old value;
// Config::sanitize clamps the rest.
std::wstring field_text(const Field& f);
void set_field_text(const Field& f, const std::wstring& text);

// The hint plus the range and the default, for the tooltip.
std::wstring field_tip(const Field& f);

// "Defaults" resets everything except what the window itself is showing.
void reset_to_defaults(Config& c);

}  // namespace cpulytics
