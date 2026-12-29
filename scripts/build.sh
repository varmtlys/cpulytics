#!/bin/sh
# Builds cpulytics on linux and macos; windows has scripts/build.ps1.
#
#   ./scripts/build.sh              build for this machine
#   ./scripts/build.sh --test       build, then run both test suites
#   ./scripts/build.sh --setcap     let the binary restore priorities (linux, sudo)
#   ./scripts/build.sh -h           the full list of options
#
# linux:  build/linux-<arch>/cpulytics, one binary, GTK 3 and AppIndicator
# macos:  build/macos/cpulytics.app, a universal (arm64 + x86_64) bundle
set -eu

usage() {
    cat <<'EOF'
usage: build.sh [options]

  -t, --test     run both test suites after building
  -r, --run      start cpulytics after building
      --setcap   linux: give the binaries CAP_SYS_NICE with sudo, so that a
                 lowered priority can be raised back (without it cpulytics
                 only watches)
  -h, --help     show this text
EOF
}

TEST=0 RUN=0 SETCAP=0
for a in "$@"; do
    case "$a" in
        -t|--test) TEST=1 ;;
        -r|--run) RUN=1 ;;
        --setcap) SETCAP=1 ;;
        -h|--help) usage; exit 0 ;;
        *) echo "build.sh: unknown option '$a'" >&2; usage >&2; exit 2 ;;
    esac
done

ROOT=$(cd "$(dirname "$0")/.." && pwd)
OS=$(uname -s)

case "$OS" in
    Linux)
        case "$(uname -m)" in
            x86_64|amd64) ARCH=x64 ;;
            aarch64|arm64) ARCH=arm64 ;;
            *) ARCH=$(uname -m) ;;
        esac
        OUT="$ROOT/build/linux-$ARCH" ;;
    Darwin) OUT="$ROOT/build/macos" ;;
    *) echo "build.sh: $OS is not supported here, on windows use scripts/build.ps1" >&2; exit 2 ;;
esac
mkdir -p "$OUT"

# Version comes from the git tag, nothing else. No version file to forget to bump.
VERSION=$(git -C "$ROOT" describe --tags --always --dirty 2>/dev/null || echo dev)
printf '#pragma once\n#define CPULYTICS_VERSION "%s"\n' "$VERSION" > "$OUT/version.h.new"
cmp -s "$OUT/version.h.new" "$OUT/version.h" 2>/dev/null && rm "$OUT/version.h.new" || mv "$OUT/version.h.new" "$OUT/version.h"
echo "cpulytics $VERSION ($OUT)"

S="$ROOT/src"
COMMON="$S/engine.cpp $S/config.cpp $S/i18n.cpp $S/app.cpp $S/fields.cpp"
FLAGS="-std=c++17 -O2 -Wall -Wextra -I$OUT -I$S"

need() {
    if ! command -v "$1" >/dev/null 2>&1; then
        echo "build.sh: '$1' not found. $2" >&2
        exit 1
    fi
}

if [ "$OS" = Linux ]; then
    CXX=${CXX:-g++}
    need "$CXX" "Install a C++17 compiler: sudo apt install g++ (or dnf install gcc-c++)."
    need pkg-config "sudo apt install pkg-config"
    # Ayatana is the maintained AppIndicator; older systems only ship the original.
    IND=ayatana-appindicator3-0.1
    pkg-config --exists "$IND" || IND=appindicator3-0.1
    for p in gtk+-3.0 "$IND" x11; do
        if ! pkg-config --exists "$p"; then
            echo "build.sh: the development files of $p are missing." >&2
            echo "  debian, ubuntu: sudo apt install libgtk-3-dev libayatana-appindicator3-dev libx11-dev" >&2
            echo "  fedora:         sudo dnf install gtk3-devel libayatana-appindicator-gtk3-devel libX11-devel" >&2
            echo "  arch:           sudo pacman -S gtk3 libayatana-appindicator libx11" >&2
            exit 1
        fi
    done
    [ "$IND" = appindicator3-0.1 ] && FLAGS="$FLAGS -DCPULYTICS_OLD_APPINDICATOR"

    # The icon travels inside the binary, so there is one file to copy around.
    {
        echo 'static const unsigned char kIconPng[] = {'
        od -An -v -tx1 "$ROOT/res/cpulytics.png" | sed 's/ *\([0-9a-f][0-9a-f]\)/0x\1,/g'
        echo '};'
    } > "$OUT/icon_png.h"

    PLAT="$S/sysinfo_linux.cpp"
    X11_LIBS=$(pkg-config --libs x11)
    # shellcheck disable=SC2086
    $CXX $FLAGS $(pkg-config --cflags gtk+-3.0 "$IND") -o "$OUT/cpulytics" \
        $COMMON $PLAT "$S/tray_linux.cpp" $(pkg-config --libs gtk+-3.0 "$IND") $X11_LIBS
    echo "  -> $OUT/cpulytics"
    APP="$OUT/cpulytics"
    TEST_LIBS="$X11_LIBS"
    TEST_FLAGS=""
else
    CXX=${CXX:-clang++}
    need "$CXX" "Install the command line tools: xcode-select --install"
    # One binary for both kinds of mac, 11.0 is the oldest that runs on arm64.
    MAC="-arch arm64 -arch x86_64 -mmacosx-version-min=11.0"
    PLAT="$S/sysinfo_mac.cpp"
    TEST_LIBS="-framework CoreFoundation -framework CoreGraphics"
    TEST_FLAGS="$MAC"
    BUNDLE="$OUT/cpulytics.app"
    mkdir -p "$BUNDLE/Contents/MacOS" "$BUNDLE/Contents/Resources"
    # shellcheck disable=SC2086
    $CXX $FLAGS $MAC -fobjc-arc -o "$BUNDLE/Contents/MacOS/cpulytics" \
        $COMMON $PLAT "$S/tray_mac.mm" $TEST_LIBS -framework Cocoa -framework UserNotifications
    cp "$ROOT/res/cpulytics.icns" "$BUNDLE/Contents/Resources/cpulytics.icns"
    # LSUIElement: a menu bar app, no dock icon and no application menu.
    cat > "$BUNDLE/Contents/Info.plist" <<EOF
<?xml version="1.0" encoding="UTF-8"?>
<!DOCTYPE plist PUBLIC "-//Apple//DTD PLIST 1.0//EN" "http://www.apple.com/DTDs/PropertyList-1.0.dtd">
<plist version="1.0">
<dict>
    <key>CFBundleIdentifier</key><string>io.github.varmtlys.cpulytics</string>
    <key>CFBundleName</key><string>cpulytics</string>
    <key>CFBundleExecutable</key><string>cpulytics</string>
    <key>CFBundleIconFile</key><string>cpulytics</string>
    <key>CFBundlePackageType</key><string>APPL</string>
    <key>CFBundleShortVersionString</key><string>${VERSION#v}</string>
    <key>CFBundleVersion</key><string>${VERSION#v}</string>
    <key>LSMinimumSystemVersion</key><string>11.0</string>
    <key>LSUIElement</key><true/>
    <key>NSHighResolutionCapable</key><true/>
    <key>NSHumanReadableCopyright</key><string>© 2026 Ildar Latypov. MIT licence.</string>
</dict>
</plist>
EOF
    # Notifications need a signed bundle; an ad hoc signature is enough for that.
    codesign --force --deep --sign - "$BUNDLE" >/dev/null 2>&1 || echo "  (codesign not available, notifications will stay silent)"
    echo "  -> $BUNDLE"
    APP="$BUNDLE/Contents/MacOS/cpulytics"
fi

grant() {
    if sudo setcap cap_sys_nice+ep "$1"; then
        echo "  CAP_SYS_NICE granted to $1"
    else
        echo "  setcap failed (is libcap installed, and is this a filesystem with extended attributes?)" >&2
    fi
}

if [ "$TEST" = 1 ]; then
    # shellcheck disable=SC2086
    $CXX $FLAGS $TEST_FLAGS -o "$OUT/test_engine" "$ROOT/tests/test_engine.cpp" $COMMON $PLAT $TEST_LIBS
    # shellcheck disable=SC2086
    $CXX $FLAGS $TEST_FLAGS -o "$OUT/test_integration" "$ROOT/tests/test_integration.cpp" $COMMON $PLAT $TEST_LIBS
    echo "  -> $OUT/test_engine, $OUT/test_integration"
    [ "$OS" = Linux ] && [ "$SETCAP" = 1 ] && grant "$OUT/test_integration"
    "$OUT/test_engine"
    "$OUT/test_integration"
    echo "all tests passed"
fi

[ "$OS" = Linux ] && [ "$SETCAP" = 1 ] && grant "$APP"

if [ "$RUN" = 1 ]; then
    if [ "$OS" = Darwin ]; then open "$BUNDLE"; else "$APP" & fi
fi
