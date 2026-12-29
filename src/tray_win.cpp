#include <windows.h>
#include <shellapi.h>

#include <string>

#include "app.h"
#include "i18n.h"
#include "settings.h"
#include "sysinfo.h"
#include "theme.h"
#include "util.h"

namespace cpulytics {
namespace {

constexpr UINT WM_TRAY = WM_APP + 1;
constexpr UINT kTimerId = 1;
constexpr UINT kIdExit = 100;
constexpr UINT kIdEnabled = 101;
constexpr UINT kIdRestoreAll = 102;
constexpr UINT kIdSettings = 103;
constexpr UINT kIdReload = 104;
constexpr UINT kIdLog = 105;
constexpr UINT kIdElevate = 106;
constexpr UINT kIdAbout = 107;
constexpr size_t kTopRows = 6;
constexpr wchar_t kWindowClass[] = L"cpulytics_hidden";

// A second launch pings the running instance instead of opening a dialog nobody
// asked for. Message only windows are invisible to HWND_BROADCAST, so the ping
// is posted to the window found by class.
UINT already_running_message() {
    static const UINT m = RegisterWindowMessageW(L"cpulytics-already-running");
    return m;
}

HWND find_running_instance() { return FindWindowExW(HWND_MESSAGE, nullptr, kWindowClass, nullptr); }

// Held for the lifetime of the process, released before handing over to an
// elevated copy of ourselves.
HANDLE g_singleton = nullptr;
constexpr wchar_t kSingletonName[] = L"Local\\cpulytics-singleton";

class App {
public:
    bool init(HINSTANCE inst);
    void shutdown();
    LRESULT wnd_proc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp);

private:
    void tick();
    void show_menu();
    void notify(const std::wstring& title, const std::wstring& text);
    void set_tip();
    void add_icon();
    void rearm();
    void open_settings();
    void restart_elevated();

    HINSTANCE inst_ = nullptr;
    HWND hwnd_ = nullptr;
    NOTIFYICONDATAW nid_{};
    HICON icon_ = nullptr;
    UINT taskbar_created_ = 0;
    Core core_;
};

App* g_app = nullptr;

LRESULT CALLBACK wnd_proc_thunk(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    return g_app ? g_app->wnd_proc(hwnd, msg, wp, lp) : DefWindowProcW(hwnd, msg, wp, lp);
}

void App::add_icon() {
    nid_ = {};
    nid_.cbSize = sizeof(nid_);
    nid_.hWnd = hwnd_;
    nid_.uID = 1;
    nid_.uFlags = NIF_ICON | NIF_MESSAGE | NIF_TIP;
    nid_.uCallbackMessage = WM_TRAY;
    nid_.hIcon = icon_;
    lstrcpynW(nid_.szTip, L"cpulytics", ARRAYSIZE(nid_.szTip));
    Shell_NotifyIconW(NIM_ADD, &nid_);
}

bool App::init(HINSTANCE inst) {
    inst_ = inst;
    core_.init();
    theme::set_mode(core_.config().theme);
    theme::init_process();  // dark popup menus and dark controls, per the chosen theme

    WNDCLASSEXW wc{};
    wc.cbSize = sizeof(wc);
    wc.lpfnWndProc = wnd_proc_thunk;
    wc.hInstance = inst;
    wc.lpszClassName = kWindowClass;
    if (!RegisterClassExW(&wc)) return false;

    hwnd_ = CreateWindowExW(0, wc.lpszClassName, L"cpulytics", 0, 0, 0, 0, 0, HWND_MESSAGE, nullptr, inst, nullptr);
    if (!hwnd_) return false;

    // Resource 1 is the icon of the executable, so the tray and explorer show
    // exactly the same image, in the size each of them asks for.
    icon_ = (HICON)LoadImageW(inst, MAKEINTRESOURCEW(1), IMAGE_ICON, GetSystemMetrics(SM_CXSMICON),
                              GetSystemMetrics(SM_CYSMICON), LR_DEFAULTCOLOR);
    taskbar_created_ = RegisterWindowMessageW(L"TaskbarCreated");
    add_icon();
    SetTimer(hwnd_, kTimerId, (UINT)core_.config().sample_interval_ms, nullptr);
    return true;
}

void App::shutdown() {
    KillTimer(hwnd_, kTimerId);
    core_.shutdown();
    Shell_NotifyIconW(NIM_DELETE, &nid_);
    if (icon_) DestroyIcon(icon_);
    icon_ = nullptr;
}

// After new settings: the theme and the sampling interval belong to the shell.
void App::rearm() {
    theme::set_mode(core_.config().theme);
    theme::init_process();
    KillTimer(hwnd_, kTimerId);
    SetTimer(hwnd_, kTimerId, (UINT)core_.config().sample_interval_ms, nullptr);
    set_tip();
}

// Settings live in their own window; the sampling timer keeps running behind it.
void App::open_settings() {
    Config cfg = core_.config();
    if (!show_settings(inst_, cfg)) return;
    core_.apply(cfg);
    rearm();
}

// Processes of other users, services and elevated programs cannot be touched
// without elevation. Restarting through the shell is the only way to ask for it.
void App::restart_elevated() {
    wchar_t exe[MAX_PATH];
    if (!GetModuleFileNameW(nullptr, exe, MAX_PATH)) return;
    if (core_.config().restore_on_exit) core_.restore_all();

    // The elevated copy starts while we are still alive: hand the singleton over
    // first, otherwise it would find us and quit again.
    if (g_singleton) {
        ReleaseMutex(g_singleton);
        CloseHandle(g_singleton);
        g_singleton = nullptr;
    }
    SHELLEXECUTEINFOW si{};
    si.cbSize = sizeof(si);
    si.lpVerb = L"runas";
    si.lpFile = exe;
    si.nShow = SW_SHOW;
    if (ShellExecuteExW(&si)) {
        if (si.hProcess) CloseHandle(si.hProcess);
        DestroyWindow(hwnd_);  // the elevated copy takes over
    } else {
        g_singleton = CreateMutexW(nullptr, TRUE, kSingletonName);  // declined, stay
        core_.log(L"elevation declined");
    }
}

void App::tick() {
    Core::Notice n;
    if (core_.tick(n)) notify(n.title, n.text);
    set_tip();
}

void App::set_tip() {
    nid_.uFlags = NIF_TIP;
    lstrcpynW(nid_.szTip, core_.tip().c_str(), ARRAYSIZE(nid_.szTip));
    Shell_NotifyIconW(NIM_MODIFY, &nid_);
}

void App::notify(const std::wstring& title, const std::wstring& text) {
    nid_.uFlags = NIF_INFO;
    nid_.dwInfoFlags = NIIF_INFO | NIIF_NOSOUND;
    lstrcpynW(nid_.szInfoTitle, title.c_str(), ARRAYSIZE(nid_.szInfoTitle));
    lstrcpynW(nid_.szInfo, text.c_str(), ARRAYSIZE(nid_.szInfo));
    Shell_NotifyIconW(NIM_MODIFY, &nid_);
}

void App::show_menu() {
    HMENU menu = CreatePopupMenu();
    if (!menu) return;

    AppendMenuW(menu, MF_STRING | MF_GRAYED, 0, core_.header().c_str());
    AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
    for (const std::wstring& row : core_.rows(kTopRows)) AppendMenuW(menu, MF_STRING | MF_GRAYED, 0, row.c_str());
    AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(menu, MF_STRING | (core_.config().enabled ? MF_CHECKED : 0), kIdEnabled, tr(S_MENU_MANAGING));
    AppendMenuW(menu, MF_STRING, kIdRestoreAll, tr(S_MENU_RESTORE_ALL));
    AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(menu, MF_STRING, kIdSettings, tr(S_MENU_SETTINGS));
    AppendMenuW(menu, MF_STRING, kIdReload, tr(S_MENU_RELOAD));
    if (!sys::is_elevated()) AppendMenuW(menu, MF_STRING, kIdElevate, tr(S_MENU_ELEVATE));
    AppendMenuW(menu, MF_STRING, kIdLog, tr(S_MENU_LOG));
    AppendMenuW(menu, MF_STRING, kIdAbout, tr(S_ABOUT));
    AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(menu, MF_STRING, kIdExit, tr(S_MENU_EXIT));

    POINT pt;
    GetCursorPos(&pt);
    SetForegroundWindow(hwnd_);  // otherwise the menu never closes on click-away
    TrackPopupMenu(menu, TPM_RIGHTBUTTON, pt.x, pt.y, 0, hwnd_, nullptr);
    PostMessageW(hwnd_, WM_NULL, 0, 0);
    DestroyMenu(menu);
}

LRESULT App::wnd_proc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    switch (msg) {
        case WM_TIMER:
            if (wp == kTimerId) tick();
            return 0;

        case WM_TRAY:
            if (LOWORD(lp) == WM_RBUTTONUP || LOWORD(lp) == WM_LBUTTONUP) show_menu();
            return 0;

        case WM_COMMAND:
            switch (LOWORD(wp)) {
                case kIdEnabled:
                    core_.set_enabled(!core_.config().enabled);
                    set_tip();
                    break;
                case kIdRestoreAll: core_.restore_all(); break;
                case kIdSettings: open_settings(); break;
                case kIdElevate: restart_elevated(); break;
                case kIdAbout: show_about(inst_, nullptr); break;
                case kIdReload:
                    core_.reload();
                    rearm();
                    break;
                case kIdLog:
                    ShellExecuteW(nullptr, L"open", Core::log_path().c_str(), nullptr, nullptr, SW_SHOW);
                    break;
                case kIdExit: DestroyWindow(hwnd); break;
            }
            return 0;

        // Light and dark switched: the menu is rebuilt on every click anyway, it
        // only needs the theme cache flushed.
        case WM_SETTINGCHANGE:
            if (lp && lstrcmpiW((const wchar_t*)lp, L"ImmersiveColorSet") == 0) theme::init_process();
            return DefWindowProcW(hwnd, msg, wp, lp);

        case WM_QUERYENDSESSION:
            if (core_.config().restore_on_exit) core_.restore_all();
            return TRUE;

        case WM_DESTROY:
            shutdown();
            PostQuitMessage(0);
            return 0;

        default:
            if (msg == taskbar_created_ && taskbar_created_) add_icon();  // explorer restarted
            if (msg == already_running_message()) {
                notify(L"cpulytics", tr(S_ALREADY_RUNNING));
                set_tip();
            }
            return DefWindowProcW(hwnd, msg, wp, lp);
    }
}

}  // namespace
}  // namespace cpulytics

int WINAPI wWinMain(HINSTANCE inst, HINSTANCE, LPWSTR, int) {
    using namespace cpulytics;

    // One instance only: two of them would fight over the same priorities, and
    // each would undo what the other just did.
    g_singleton = CreateMutexW(nullptr, TRUE, kSingletonName);
    if (!g_singleton || GetLastError() == ERROR_ALREADY_EXISTS) {
        if (HWND running = find_running_instance()) PostMessageW(running, already_running_message(), 0, 0);
        if (g_singleton) CloseHandle(g_singleton);
        return 0;
    }

    App app;
    g_app = &app;
    int rc = 1;
    if (app.init(inst)) {
        MSG msg;
        while (GetMessageW(&msg, nullptr, 0, 0) > 0) {
            TranslateMessage(&msg);
            DispatchMessageW(&msg);
        }
        rc = (int)msg.wParam;
    }
    g_app = nullptr;
    if (g_singleton) {
        ReleaseMutex(g_singleton);
        CloseHandle(g_singleton);
    }
    return rc;
}
