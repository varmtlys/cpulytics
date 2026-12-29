// Linux shell: an AppIndicator (the tray of KDE, XFCE, Cinnamon, Budgie, and of
// GNOME with the AppIndicator extension), a GTK 3 settings window built from the
// shared field table, and notifications over the freedesktop D-Bus interface.
#include <gtk/gtk.h>
#include <glib-unix.h>
#ifdef CPULYTICS_OLD_APPINDICATOR
#include <libappindicator/app-indicator.h>
#else
#include <libayatana-appindicator/app-indicator.h>
#endif
#include <fcntl.h>
#include <sys/file.h>
#include <unistd.h>

#include <csignal>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <string>
#include <vector>

#include "app.h"
#include "fields.h"
#include "i18n.h"
#include "icon_png.h"
#include "sysinfo.h"
#include "util.h"

using namespace cpulytics;

namespace {

constexpr size_t kTopRows = 6;
const wchar_t* const kThemes[] = {L"system", L"dark", L"light"};
const Str kThemeNames[] = {S_THEME_SYSTEM, S_THEME_DARK, S_THEME_LIGHT};

std::string u8(const wchar_t* s) { return narrow(s); }
std::string u8(const std::wstring& s) { return narrow(s); }

struct Tray {
    Core core;
    AppIndicator* indicator = nullptr;
    GtkWidget* menu = nullptr;
    GtkWidget* header = nullptr;
    GtkWidget* rows[kTopRows] = {};
    GtkWidget* enabled = nullptr;
    guint timer = 0;
    bool updating = false;  // set while the check item is changed from code
    bool busy = false;      // a window of ours is open
    std::string icon_path;
    GDBusConnection* bus = nullptr;
};

Tray g;

// The indicator wants an icon by name from a directory, so the one embedded in
// the binary is written to the cache directory once.
void write_icon() {
    const char* xdg = std::getenv("XDG_CACHE_HOME");
    const char* home = std::getenv("HOME");
    const std::filesystem::path dir = (xdg && *xdg == '/' ? std::filesystem::path(xdg)
                                                          : std::filesystem::path(home ? home : "/tmp") / ".cache") /
                                      "cpulytics";
    std::error_code ec;
    std::filesystem::create_directories(dir, ec);
    g.icon_path = (dir / "cpulytics.png").string();
    std::ofstream out(g.icon_path, std::ios::binary | std::ios::trunc);
    out.write((const char*)kIconPng, sizeof(kIconPng));
}

void notify(const std::wstring& title, const std::wstring& text) {
    if (!g.bus) g.bus = g_bus_get_sync(G_BUS_TYPE_SESSION, nullptr, nullptr);
    if (!g.bus) return;
    g_dbus_connection_call(g.bus, "org.freedesktop.Notifications", "/org/freedesktop/Notifications",
                           "org.freedesktop.Notifications", "Notify",
                           g_variant_new("(susssasa{sv}i)", "cpulytics", 0u, g.icon_path.c_str(), u8(title).c_str(),
                                         u8(text).c_str(), nullptr, nullptr, -1),
                           nullptr, G_DBUS_CALL_FLAGS_NONE, -1, nullptr, nullptr, nullptr);
}

// Prefer-dark only: a light pick on a system whose theme is itself
// dark stays dark, switching the whole gtk theme would override the user's.
void apply_theme(const std::wstring& theme) {
    GtkSettings* s = gtk_settings_get_default();
    if (!s) return;
    static gboolean initial = [s] {
        gboolean v = FALSE;
        g_object_get(s, "gtk-application-prefer-dark-theme", &v, nullptr);
        return v;
    }();
    const gboolean dark = theme == L"dark" ? TRUE : theme == L"light" ? FALSE : initial;
    g_object_set(s, "gtk-application-prefer-dark-theme", dark, nullptr);
}

void refresh() {
    const auto rows = g.core.rows(kTopRows);
    for (size_t i = 0; i < kTopRows; ++i) {
        if (i < rows.size()) {
            gtk_menu_item_set_label(GTK_MENU_ITEM(g.rows[i]), u8(rows[i]).c_str());
            gtk_widget_show(g.rows[i]);
        } else {
            gtk_widget_hide(g.rows[i]);
        }
    }
    app_indicator_set_title(g.indicator, u8(g.core.tip()).c_str());
    g.updating = true;
    gtk_check_menu_item_set_active(GTK_CHECK_MENU_ITEM(g.enabled), g.core.config().enabled);
    g.updating = false;
}

gboolean on_tick(gpointer) {
    Core::Notice n;
    if (g.core.tick(n)) notify(n.title, n.text);
    refresh();
    return G_SOURCE_CONTINUE;
}

void rearm() {
    if (g.timer) g_source_remove(g.timer);
    g.timer = g_timeout_add((guint)g.core.config().sample_interval_ms, on_tick, nullptr);
}

// ---- settings window ---------------------------------------------------------

constexpr int kRelaunch = 100;
constexpr int kDefaults = 101;

struct Settings {
    Config cfg;
    std::vector<Field> fields;
    std::vector<GtkWidget*> ctrl;
    GtkWidget* dialog = nullptr;
};

void fill(Settings& s) {
    for (size_t i = 0; i < s.fields.size(); ++i) {
        if (s.fields[i].kind == Kind::Bool)
            gtk_toggle_button_set_active(GTK_TOGGLE_BUTTON(s.ctrl[i]), *(bool*)s.fields[i].ptr);
        else
            gtk_entry_set_text(GTK_ENTRY(s.ctrl[i]), u8(field_text(s.fields[i])).c_str());
    }
}

// Anything unparsable keeps its previous value, sanitize() clamps the rest.
void read(Settings& s) {
    for (size_t i = 0; i < s.fields.size(); ++i) {
        const Field& f = s.fields[i];
        if (f.kind == Kind::Bool)
            *(bool*)f.ptr = f.available && gtk_toggle_button_get_active(GTK_TOGGLE_BUTTON(s.ctrl[i]));
        else
            set_field_text(f, widen(gtk_entry_get_text(GTK_ENTRY(s.ctrl[i]))));
    }
    s.cfg.sanitize();
}

GtkWidget* label(const std::wstring& text, float xalign, bool dim) {
    GtkWidget* l = gtk_label_new(u8(text).c_str());
    gtk_label_set_xalign(GTK_LABEL(l), xalign);
    if (dim) gtk_style_context_add_class(gtk_widget_get_style_context(l), "dim-label");
    return l;
}

// Language and theme change how the window itself looks, so picking one builds
// it again rather than trying to repaint in place.
void on_language(GtkComboBox* box, gpointer p) {
    auto* s = (Settings*)p;
    const int i = gtk_combo_box_get_active(box);
    if (i < 0) return;
    read(*s);
    s->cfg.language = language_codes()[i];
    set_language(s->cfg.language);
    gtk_dialog_response(GTK_DIALOG(s->dialog), kRelaunch);
}

void on_theme(GtkComboBox* box, gpointer p) {
    auto* s = (Settings*)p;
    const int i = gtk_combo_box_get_active(box);
    if (i < 0) return;
    read(*s);
    s->cfg.theme = kThemes[i];
    apply_theme(s->cfg.theme);
    gtk_dialog_response(GTK_DIALOG(s->dialog), kRelaunch);
}

bool show_settings(Config& cfg) {
    Settings s;
    s.cfg = cfg;
    s.fields = fields_of(s.cfg);
    bool saved = false;

    for (;;) {
        // Arabic mirrors the whole layout, the way the desktop does in Arabic.
        gtk_widget_set_default_direction(rtl() ? GTK_TEXT_DIR_RTL : GTK_TEXT_DIR_LTR);
        s.dialog = gtk_dialog_new_with_buttons(u8(tr(S_SETTINGS_TITLE)).c_str(), nullptr, (GtkDialogFlags)0,
                                               u8(tr(S_DEFAULTS)).c_str(), kDefaults, u8(tr(S_CANCEL)).c_str(),
                                               GTK_RESPONSE_CANCEL, u8(tr(S_SAVE)).c_str(), GTK_RESPONSE_ACCEPT,
                                               nullptr);
        gtk_dialog_set_default_response(GTK_DIALOG(s.dialog), GTK_RESPONSE_ACCEPT);
        gtk_window_set_resizable(GTK_WINDOW(s.dialog), FALSE);

        GtkWidget* grid = gtk_grid_new();
        gtk_grid_set_row_spacing(GTK_GRID(grid), 6);
        gtk_grid_set_column_spacing(GTK_GRID(grid), 12);
        gtk_container_set_border_width(GTK_CONTAINER(grid), 14);
        gtk_container_add(GTK_CONTAINER(gtk_dialog_get_content_area(GTK_DIALOG(s.dialog))), grid);

        int row = 0;
        {
            GtkWidget* lang = gtk_combo_box_text_new();
            int selected = 0;
            for (int i = 0; language_codes()[i]; ++i) {
                gtk_combo_box_text_append_text(GTK_COMBO_BOX_TEXT(lang), u8(language_name((size_t)i)).c_str());
                if (s.cfg.language == language_codes()[i]) selected = i;
            }
            gtk_combo_box_set_active(GTK_COMBO_BOX(lang), selected);
            g_signal_connect(lang, "changed", G_CALLBACK(on_language), &s);
            gtk_grid_attach(GTK_GRID(grid), label(tr(S_LANGUAGE), 1.0f, false), 0, row, 1, 1);
            gtk_grid_attach(GTK_GRID(grid), lang, 1, row++, 2, 1);

            GtkWidget* theme = gtk_combo_box_text_new();
            selected = 0;
            for (int i = 0; i < 3; ++i) {
                gtk_combo_box_text_append_text(GTK_COMBO_BOX_TEXT(theme), u8(tr(kThemeNames[i])).c_str());
                if (s.cfg.theme == kThemes[i]) selected = i;
            }
            gtk_combo_box_set_active(GTK_COMBO_BOX(theme), selected);
            g_signal_connect(theme, "changed", G_CALLBACK(on_theme), &s);
            gtk_grid_attach(GTK_GRID(grid), label(tr(S_THEME), 1.0f, false), 0, row, 1, 1);
            gtk_grid_attach(GTK_GRID(grid), theme, 1, row++, 2, 1);
        }

        s.ctrl.assign(s.fields.size(), nullptr);
        for (size_t i = 0; i < s.fields.size(); ++i) {
            const Field& f = s.fields[i];
            GtkWidget* c;
            if (f.kind == Kind::Bool) {
                c = gtk_check_button_new_with_label(u8(tr(f.label)).c_str());
                gtk_grid_attach(GTK_GRID(grid), c, 0, row, 2, 1);
            } else {
                c = gtk_entry_new();
                gtk_entry_set_activates_default(GTK_ENTRY(c), TRUE);
                gtk_entry_set_width_chars(GTK_ENTRY(c), f.kind == Kind::Text ? 40 : 8);
                gtk_grid_attach(GTK_GRID(grid), label(tr(f.label), 1.0f, false), 0, row, 1, 1);
                gtk_grid_attach(GTK_GRID(grid), c, 1, row, f.kind == Kind::Text ? 2 : 1, 1);
            }
            gtk_widget_set_sensitive(c, f.available);
            // Hovering repeats the hint and adds the range and the default.
            gtk_widget_set_tooltip_text(c, u8(field_tip(f)).c_str());
            if (f.kind != Kind::Text)
                gtk_grid_attach(GTK_GRID(grid), label(tr(f.available ? f.hint : f.unavailable), 0.0f, true), 2, row,
                                1, 1);
            s.ctrl[i] = c;
            ++row;
        }
        fill(s);

        gtk_window_set_icon_from_file(GTK_WINDOW(s.dialog), g.icon_path.c_str(), nullptr);
        gtk_widget_show_all(s.dialog);
        gtk_window_present(GTK_WINDOW(s.dialog));

        int r;
        while ((r = gtk_dialog_run(GTK_DIALOG(s.dialog))) == kDefaults) {
            reset_to_defaults(s.cfg);
            fill(s);
        }
        if (r == GTK_RESPONSE_ACCEPT) {
            read(s);
            s.cfg.save();
            saved = true;
        }
        gtk_widget_destroy(s.dialog);
        if (r != kRelaunch) break;
    }
    if (saved) cfg = s.cfg;
    // A cancelled pick must not stick.
    set_language(cfg.language);
    apply_theme(cfg.theme);
    return saved;
}

// ---- menu --------------------------------------------------------------------

void build_menu();

// The menu is replaced from inside the handler of one of its own items, so the
// swap waits until that handler has returned.
void rebuild_later() {
    g_idle_add(+[](gpointer) -> gboolean {
        build_menu();
        return G_SOURCE_REMOVE;
    }, nullptr);
}

void on_settings(GtkMenuItem*, gpointer) {
    if (g.busy) return;
    g.busy = true;
    Config cfg = g.core.config();
    if (show_settings(cfg)) {
        g.core.apply(cfg);
        apply_theme(cfg.theme);
        rearm();
        rebuild_later();  // the language may have changed
    }
    g.busy = false;
}

void on_reload(GtkMenuItem*, gpointer) {
    g.core.reload();
    apply_theme(g.core.config().theme);
    rearm();
    rebuild_later();
}

void on_enabled(GtkCheckMenuItem* item, gpointer) {
    if (g.updating) return;
    g.core.set_enabled(gtk_check_menu_item_get_active(item));
    refresh();
}

void on_restore(GtkMenuItem*, gpointer) { g.core.restore_all(); }

void on_log(GtkMenuItem*, gpointer) {
    gchar* uri = g_filename_to_uri(Core::log_path().c_str(), nullptr, nullptr);
    if (uri) g_app_info_launch_default_for_uri(uri, nullptr, nullptr);
    g_free(uri);
}

void on_about(GtkMenuItem*, gpointer) {
    if (g.busy) return;
    g.busy = true;
    GdkPixbuf* logo = gdk_pixbuf_new_from_file_at_size(g.icon_path.c_str(), 96, 96, nullptr);
    GtkWidget* d = gtk_about_dialog_new();
    GtkAboutDialog* a = GTK_ABOUT_DIALOG(d);
    gtk_window_set_title(GTK_WINDOW(d), u8(tr(S_ABOUT)).c_str());
    gtk_about_dialog_set_program_name(a, "cpulytics");
    gtk_about_dialog_set_version(a, CPULYTICS_VERSION);
    gtk_about_dialog_set_comments(a, u8(tr(S_ABOUT_TAGLINE)).c_str());
    gtk_about_dialog_set_copyright(a, "© 2026 Ildar Latypov <varmtlys@gmail.com>");
    gtk_about_dialog_set_license_type(a, GTK_LICENSE_MIT_X11);
    gtk_about_dialog_set_website(a, "https://github.com/varmtlys/cpulytics");
    if (logo) gtk_about_dialog_set_logo(a, logo);
    gtk_dialog_run(GTK_DIALOG(d));
    gtk_widget_destroy(d);
    if (logo) g_object_unref(logo);
    g.busy = false;
}

// Shows the one command that lifts the watch only mode, ready to copy.
void on_setcap(GtkMenuItem*, gpointer) {
    if (g.busy) return;
    g.busy = true;
    std::error_code ec;
    const std::string exe = std::filesystem::read_symlink("/proc/self/exe", ec).string();
    const std::string cmd = "sudo setcap cap_sys_nice+ep '" + exe + "'";
    GtkWidget* d = gtk_message_dialog_new(nullptr, (GtkDialogFlags)0, GTK_MESSAGE_INFO, GTK_BUTTONS_CLOSE, "%s",
                                          u8(tr(S_SETCAP_TEXT)).c_str());
    gtk_message_dialog_format_secondary_text(GTK_MESSAGE_DIALOG(d), "%s", cmd.c_str());
    // The secondary label holds the command: selectable, so it can be copied.
    GtkWidget* area = gtk_message_dialog_get_message_area(GTK_MESSAGE_DIALOG(d));
    GList* kids = gtk_container_get_children(GTK_CONTAINER(area));
    for (GList* k = kids; k; k = k->next)
        if (GTK_IS_LABEL(k->data)) gtk_label_set_selectable(GTK_LABEL(k->data), TRUE);
    g_list_free(kids);
    gtk_window_set_title(GTK_WINDOW(d), "cpulytics");
    gtk_dialog_run(GTK_DIALOG(d));
    gtk_widget_destroy(d);
    g.busy = false;
}

GtkWidget* item(GtkWidget* menu, const std::wstring& text, GCallback cb) {
    GtkWidget* i = gtk_menu_item_new_with_label(u8(text).c_str());
    if (cb) g_signal_connect(i, "activate", cb, nullptr);
    else gtk_widget_set_sensitive(i, FALSE);
    gtk_menu_shell_append(GTK_MENU_SHELL(menu), i);
    return i;
}

void separator(GtkWidget* menu) { gtk_menu_shell_append(GTK_MENU_SHELL(menu), gtk_separator_menu_item_new()); }

// The indicator shows a menu it was given; there is no hook to fill it when it
// opens, so the rows are fixed items whose labels the timer keeps current.
void build_menu() {
    GtkWidget* menu = gtk_menu_new();
    g.header = item(menu, g.core.header(), nullptr);
    separator(menu);
    for (auto& r : g.rows) r = item(menu, L"", nullptr);
    separator(menu);
    g.enabled = gtk_check_menu_item_new_with_label(u8(tr(S_MENU_MANAGING)).c_str());
    g_signal_connect(g.enabled, "toggled", G_CALLBACK(on_enabled), nullptr);
    gtk_menu_shell_append(GTK_MENU_SHELL(menu), g.enabled);
    item(menu, tr(S_MENU_RESTORE_ALL), G_CALLBACK(on_restore));
    separator(menu);
    item(menu, tr(S_MENU_SETTINGS), G_CALLBACK(on_settings));
    item(menu, tr(S_MENU_RELOAD), G_CALLBACK(on_reload));
    if (!sys::can_restore()) item(menu, tr(S_MENU_SETCAP), G_CALLBACK(on_setcap));
    item(menu, tr(S_MENU_LOG), G_CALLBACK(on_log));
    item(menu, tr(S_ABOUT), G_CALLBACK(on_about));
    separator(menu);
    item(menu, tr(S_MENU_EXIT), G_CALLBACK(+[](GtkMenuItem*, gpointer) { gtk_main_quit(); }));
    gtk_widget_show_all(menu);

    app_indicator_set_menu(g.indicator, GTK_MENU(menu));
    if (g.menu) gtk_widget_destroy(g.menu);
    g.menu = menu;
    refresh();
}

// One instance only: two of them would fight over the same priorities. The lock
// is released by the kernel when the process ends, however it ends.
bool claim_instance() {
    std::error_code ec;
    std::filesystem::create_directories(Core::dir(), ec);
    const int fd = open((Core::dir() / "cpulytics.lock").c_str(), O_CREAT | O_RDWR | O_CLOEXEC, 0600);
    return fd >= 0 && flock(fd, LOCK_EX | LOCK_NB) == 0;  // fd stays open on purpose
}

}  // namespace

int main(int argc, char** argv) {
    gtk_init(&argc, &argv);
    write_icon();

    if (!claim_instance()) {
        Config cfg = Config::load();
        set_language(cfg.language);
        notify(L"cpulytics", tr(S_ALREADY_RUNNING));
        if (g.bus) g_dbus_connection_flush_sync(g.bus, nullptr, nullptr);
        return 0;
    }

    g.core.init();
    apply_theme(g.core.config().theme);
    gtk_window_set_default_icon_from_file(g.icon_path.c_str(), nullptr);

    // ayatana marks its gtk 3 library deprecated in favour of a glib only one
    // that most distributions do not ship yet; this one is what every tray reads.
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wdeprecated-declarations"
    g.indicator = app_indicator_new("cpulytics", "cpulytics", APP_INDICATOR_CATEGORY_APPLICATION_STATUS);
#pragma GCC diagnostic pop
    app_indicator_set_icon_theme_path(g.indicator, std::filesystem::path(g.icon_path).parent_path().c_str());
    app_indicator_set_icon_full(g.indicator, "cpulytics", "cpulytics");
    app_indicator_set_status(g.indicator, APP_INDICATOR_STATUS_ACTIVE);
    build_menu();
    rearm();

    // Logout and a plain kill both arrive as signals: leave through the main loop
    // so restore_on_exit still runs.
    for (int sig : {SIGTERM, SIGINT, SIGHUP})
        g_unix_signal_add(sig, +[](gpointer) -> gboolean {
            gtk_main_quit();
            return G_SOURCE_REMOVE;
        }, nullptr);

    gtk_main();
    g.core.shutdown();
    return 0;
}
