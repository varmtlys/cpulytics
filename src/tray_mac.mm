// macOS shell: a menu bar item, a settings window built from the shared field
// table, the standard about panel, and user notifications.
#import <Cocoa/Cocoa.h>
#import <UserNotifications/UserNotifications.h>

#include <fcntl.h>
#include <sys/file.h>
#include <unistd.h>

#include <csignal>
#include <filesystem>
#include <string>
#include <vector>

#include "app.h"
#include "fields.h"
#include "i18n.h"
#include "sysinfo.h"
#include "util.h"

using namespace cpulytics;

namespace {

constexpr size_t kTopRows = 6;
const wchar_t* const kThemes[] = {L"system", L"dark", L"light"};
const Str kThemeNames[] = {S_THEME_SYSTEM, S_THEME_DARK, S_THEME_LIGHT};

Core g_core;

NSString* ns(const std::wstring& s) { return [NSString stringWithUTF8String:narrow(s).c_str()] ?: @""; }
NSString* ns(const wchar_t* s) { return ns(std::wstring(s)); }
std::wstring ws(NSString* s) { return widen(s.UTF8String ? s.UTF8String : ""); }

void apply_theme(const std::wstring& theme) {
    NSApp.appearance = theme == L"dark"    ? [NSAppearance appearanceNamed:NSAppearanceNameDarkAqua]
                       : theme == L"light" ? [NSAppearance appearanceNamed:NSAppearanceNameAqua]
                                           : nil;  // follow the system
}

// Notifications belong to a bundle; a bare binary (the tests, a debug run)
// has none, and asking the center then would throw.
bool can_notify() { return NSBundle.mainBundle.bundleIdentifier != nil; }

void notify(const std::wstring& title, const std::wstring& text) {
    if (!can_notify()) return;
    UNMutableNotificationContent* c = [UNMutableNotificationContent new];
    c.title = ns(title);
    c.body = ns(text);
    UNNotificationRequest* r = [UNNotificationRequest requestWithIdentifier:NSUUID.UUID.UUIDString
                                                                    content:c
                                                                    trigger:nil];
    [UNUserNotificationCenter.currentNotificationCenter addNotificationRequest:r withCompletionHandler:nil];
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

// ---- settings window ---------------------------------------------------------

@interface SettingsController : NSObject <NSWindowDelegate> {
@public
    Config cfg;
    std::vector<Field> fields;
    std::vector<NSControl*> ctrl;
    NSWindow* window;
    bool saved;
    bool relaunch;
}
@end

@implementation SettingsController

- (void)fill {
    for (size_t i = 0; i < fields.size(); ++i) {
        if (fields[i].kind == Kind::Bool)
            ((NSButton*)ctrl[i]).state = *(bool*)fields[i].ptr ? NSControlStateValueOn : NSControlStateValueOff;
        else
            ((NSTextField*)ctrl[i]).stringValue = ns(field_text(fields[i]));
    }
}

// Anything unparsable keeps its previous value, sanitize() clamps the rest.
- (void)read {
    for (size_t i = 0; i < fields.size(); ++i) {
        const Field& f = fields[i];
        if (f.kind == Kind::Bool)
            *(bool*)f.ptr = f.available && ((NSButton*)ctrl[i]).state == NSControlStateValueOn;
        else
            set_field_text(f, ws(((NSTextField*)ctrl[i]).stringValue));
    }
    cfg.sanitize();
}

- (void)save:(id)sender {
    [self read];
    cfg.save();
    saved = true;
    [NSApp stopModal];
}

- (void)cancel:(id)sender {
    [NSApp stopModal];
}

- (void)defaults:(id)sender {
    reset_to_defaults(cfg);
    [self fill];
}

// Language and theme change how the window itself looks, so picking one builds
// it again rather than trying to repaint in place.
- (void)language:(NSPopUpButton*)sender {
    [self read];
    cfg.language = language_codes()[sender.indexOfSelectedItem];
    set_language(cfg.language);
    relaunch = true;
    [NSApp stopModal];
}

- (void)theme:(NSPopUpButton*)sender {
    [self read];
    cfg.theme = kThemes[sender.indexOfSelectedItem];
    apply_theme(cfg.theme);
    relaunch = true;
    [NSApp stopModal];
}

- (void)windowWillClose:(NSNotification*)n {
    [NSApp stopModal];
}

- (NSTextField*)label:(const std::wstring&)text dim:(bool)dim {
    NSTextField* l = [NSTextField labelWithString:ns(text)];
    if (dim) l.textColor = NSColor.secondaryLabelColor;
    return l;
}

- (NSPopUpButton*)picker:(SEL)action {
    NSPopUpButton* p = [[NSPopUpButton alloc] initWithFrame:NSZeroRect pullsDown:NO];
    p.target = self;
    p.action = action;
    return p;
}

- (void)build {
    window = [[NSWindow alloc] initWithContentRect:NSMakeRect(0, 0, 640, 600)
                                         styleMask:NSWindowStyleMaskTitled | NSWindowStyleMaskClosable
                                           backing:NSBackingStoreBuffered
                                             defer:NO];
    window.title = ns(tr(S_SETTINGS_TITLE));
    window.releasedWhenClosed = NO;
    window.delegate = self;

    NSMutableArray<NSArray<NSView*>*>* rows = [NSMutableArray array];
    NSView* empty = NSGridCell.emptyContentView;

    NSPopUpButton* lang = [self picker:@selector(language:)];
    for (int i = 0; language_codes()[i]; ++i) {
        [lang addItemWithTitle:ns(language_name((size_t)i))];
        if (cfg.language == language_codes()[i]) [lang selectItemAtIndex:i];
    }
    [rows addObject:@[ [self label:tr(S_LANGUAGE) dim:false], lang, empty ]];

    NSPopUpButton* theme = [self picker:@selector(theme:)];
    for (int i = 0; i < 3; ++i) {
        [theme addItemWithTitle:ns(tr(kThemeNames[i]))];
        if (cfg.theme == kThemes[i]) [theme selectItemAtIndex:i];
    }
    [rows addObject:@[ [self label:tr(S_THEME) dim:false], theme, empty ]];

    ctrl.assign(fields.size(), nil);
    for (size_t i = 0; i < fields.size(); ++i) {
        const Field& f = fields[i];
        NSControl* c;
        NSView* left = empty;
        if (f.kind == Kind::Bool) {
            c = [NSButton checkboxWithTitle:ns(tr(f.label)) target:nil action:nil];
        } else {
            NSTextField* t = [NSTextField textFieldWithString:@""];
            [t.widthAnchor constraintEqualToConstant:f.kind == Kind::Text ? 300 : 80].active = YES;
            c = t;
            left = [self label:tr(f.label) dim:false];
        }
        c.enabled = f.available;
        // Hovering repeats the hint and adds the range and the default.
        c.toolTip = ns(field_tip(f));
        NSView* hint = f.kind == Kind::Text ? empty : [self label:tr(f.available ? f.hint : f.unavailable) dim:true];
        [rows addObject:@[ left, c, hint ]];
        ctrl[i] = c;
    }

    NSGridView* grid = [NSGridView gridViewWithViews:rows];
    grid.rowSpacing = 8;
    grid.columnSpacing = 12;
    [grid columnAtIndex:0].xPlacement = NSGridCellPlacementTrailing;
    for (NSInteger r = 0; r < grid.numberOfRows; ++r) [grid rowAtIndex:r].yPlacement = NSGridCellPlacementCenter;

    NSButton* defaults = [NSButton buttonWithTitle:ns(tr(S_DEFAULTS)) target:self action:@selector(defaults:)];
    NSButton* cancel = [NSButton buttonWithTitle:ns(tr(S_CANCEL)) target:self action:@selector(cancel:)];
    cancel.keyEquivalent = @"\033";
    NSButton* save = [NSButton buttonWithTitle:ns(tr(S_SAVE)) target:self action:@selector(save:)];
    save.keyEquivalent = @"\r";
    NSView* spring = [NSView new];
    [spring setContentHuggingPriority:1 forOrientation:NSLayoutConstraintOrientationHorizontal];
    NSStackView* buttons = [NSStackView stackViewWithViews:@[ defaults, spring, cancel, save ]];

    NSStackView* all = [NSStackView stackViewWithViews:@[ grid, buttons ]];
    all.orientation = NSUserInterfaceLayoutOrientationVertical;
    all.alignment = NSLayoutAttributeLeading;
    all.spacing = 18;
    all.edgeInsets = NSEdgeInsetsMake(20, 20, 20, 20);
    [buttons.widthAnchor constraintEqualToAnchor:grid.widthAnchor].active = YES;
    // Arabic mirrors the whole layout, the way the system does in Arabic.
    all.userInterfaceLayoutDirection =
        rtl() ? NSUserInterfaceLayoutDirectionRightToLeft : NSUserInterfaceLayoutDirectionLeftToRight;
    window.contentView = all;
    [self fill];
    [window center];
}

@end

bool show_settings(Config& cfg) {
    SettingsController* s = [SettingsController new];
    s->cfg = cfg;
    s->fields = fields_of(s->cfg);
    s->saved = false;
    do {
        s->relaunch = false;
        [s build];
        [NSApp activateIgnoringOtherApps:YES];
        [s->window makeKeyAndOrderFront:nil];
        // The sampling timer runs in the common modes, so it keeps ticking here.
        [NSApp runModalForWindow:s->window];
        s->window.delegate = nil;
        [s->window orderOut:nil];
        s->window = nil;
    } while (s->relaunch && !s->saved);
    if (s->saved) cfg = s->cfg;
    // A cancelled pick must not stick.
    set_language(cfg.language);
    apply_theme(cfg.theme);
    return s->saved;
}

// ---- menu bar ----------------------------------------------------------------

@interface AppDelegate : NSObject <NSApplicationDelegate, NSMenuDelegate, UNUserNotificationCenterDelegate>
@property(strong) NSStatusItem* item;
@property(strong) NSTimer* timer;
@property(strong) dispatch_source_t term;
@end

@implementation AppDelegate

- (void)rearm {
    [self.timer invalidate];
    self.timer = [NSTimer timerWithTimeInterval:g_core.config().sample_interval_ms / 1000.0
                                         target:self
                                       selector:@selector(tick:)
                                       userInfo:nil
                                        repeats:YES];
    [NSRunLoop.mainRunLoop addTimer:self.timer forMode:NSRunLoopCommonModes];
}

- (void)tick:(NSTimer*)t {
    Core::Notice n;
    if (g_core.tick(n)) notify(n.title, n.text);
    self.item.button.toolTip = ns(g_core.tip());
}

- (void)applicationDidFinishLaunching:(NSNotification*)n {
    g_core.init();
    apply_theme(g_core.config().theme);

    self.item = [NSStatusBar.systemStatusBar statusItemWithLength:NSVariableStatusItemLength];
    NSImage* icon = [NSImage imageNamed:@"cpulytics"];
    if (icon) {
        icon.size = NSMakeSize(18, 18);
        self.item.button.image = icon;
    } else {
        self.item.button.title = @"cpu";
    }
    self.item.button.toolTip = ns(g_core.tip());
    NSMenu* menu = [NSMenu new];
    menu.delegate = self;
    menu.autoenablesItems = NO;
    self.item.menu = menu;

    if (can_notify()) {
        UNUserNotificationCenter* center = UNUserNotificationCenter.currentNotificationCenter;
        center.delegate = self;
        [center requestAuthorizationWithOptions:UNAuthorizationOptionAlert
                              completionHandler:^(BOOL, NSError*){
                              }];
    }

    // Logout and a plain kill both arrive as signals: leave through terminate so
    // restore_on_exit still runs.
    signal(SIGTERM, SIG_IGN);
    self.term = dispatch_source_create(DISPATCH_SOURCE_TYPE_SIGNAL, SIGTERM, 0, dispatch_get_main_queue());
    dispatch_source_set_event_handler(self.term, ^{
      [NSApp terminate:nil];
    });
    dispatch_resume(self.term);

    [self rearm];
}

- (void)applicationWillTerminate:(NSNotification*)n {
    g_core.shutdown();
}

// A menu bar app is often the active one; without this its own notifications
// would be swallowed instead of shown.
- (void)userNotificationCenter:(UNUserNotificationCenter*)center
       willPresentNotification:(UNNotification*)notification
         withCompletionHandler:(void (^)(UNNotificationPresentationOptions))done {
    done(UNNotificationPresentationOptionBanner | UNNotificationPresentationOptionList);
}

- (NSMenuItem*)add:(NSMenu*)menu title:(const std::wstring&)title action:(SEL)action {
    NSMenuItem* i = [menu addItemWithTitle:ns(title) action:action keyEquivalent:@""];
    i.target = self;
    i.enabled = action != nil;
    return i;
}

// Built afresh every time it opens, so the rows are current and the language
// follows the settings.
- (void)menuNeedsUpdate:(NSMenu*)menu {
    [menu removeAllItems];
    [self add:menu title:g_core.header() action:nil];
    [menu addItem:NSMenuItem.separatorItem];
    for (const std::wstring& row : g_core.rows(kTopRows)) [self add:menu title:row action:nil];
    [menu addItem:NSMenuItem.separatorItem];
    NSMenuItem* on = [self add:menu title:tr(S_MENU_MANAGING) action:@selector(toggle:)];
    on.state = g_core.config().enabled ? NSControlStateValueOn : NSControlStateValueOff;
    [self add:menu title:tr(S_MENU_RESTORE_ALL) action:@selector(restoreAll:)];
    [menu addItem:NSMenuItem.separatorItem];
    [self add:menu title:tr(S_MENU_SETTINGS) action:@selector(settings:)];
    [self add:menu title:tr(S_MENU_RELOAD) action:@selector(reload:)];
    [self add:menu title:tr(S_MENU_LOG) action:@selector(openLog:)];
    [self add:menu title:tr(S_ABOUT) action:@selector(about:)];
    [menu addItem:NSMenuItem.separatorItem];
    [self add:menu title:tr(S_MENU_EXIT) action:@selector(quit:)];
}

- (void)toggle:(id)sender {
    g_core.set_enabled(!g_core.config().enabled);
}

- (void)restoreAll:(id)sender {
    g_core.restore_all();
}

- (void)settings:(id)sender {
    Config cfg = g_core.config();
    if (!show_settings(cfg)) return;
    g_core.apply(cfg);
    apply_theme(cfg.theme);
    [self rearm];
}

- (void)reload:(id)sender {
    g_core.reload();
    apply_theme(g_core.config().theme);
    [self rearm];
}

- (void)openLog:(id)sender {
    [NSWorkspace.sharedWorkspace openURL:[NSURL fileURLWithPath:@(Core::log_path().c_str())]];
}

- (void)about:(id)sender {
    NSString* credits = [NSString stringWithFormat:@"%@\n%@", ns(tr(S_ABOUT_TAGLINE)), ns(tr(S_ABOUT_LICENSE))];
    [NSApp activateIgnoringOtherApps:YES];
    [NSApp orderFrontStandardAboutPanelWithOptions:@{
        NSAboutPanelOptionApplicationName : @"cpulytics",
        NSAboutPanelOptionApplicationVersion : @CPULYTICS_VERSION,
        NSAboutPanelOptionVersion : @"",
        NSAboutPanelOptionCredits : [[NSAttributedString alloc] initWithString:credits],
        @"Copyright" : @"© 2026 Ildar Latypov <varmtlys@gmail.com>",
    }];
}

- (void)quit:(id)sender {
    [NSApp terminate:nil];
}

@end

int main(int, char**) {
    @autoreleasepool {
        if (!claim_instance()) return 0;
        NSApplication* app = NSApplication.sharedApplication;
        // No dock icon even when started as a bare binary; the bundle says the
        // same through LSUIElement.
        app.activationPolicy = NSApplicationActivationPolicyAccessory;
        AppDelegate* delegate = [AppDelegate new];
        app.delegate = delegate;
        [app run];
    }
    return 0;
}
