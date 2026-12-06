#!/bin/zsh
setopt NULL_GLOB
set -u

script_path="${1:?usage: wsm-install-xip-tests.sh <path-to-wsm-install.sh>}"
script_abs="${script_path:A}"
base=$(mktemp -d /tmp/wsm-xip-tests.XXXXXXXX) || exit 1
cleanup() {
    case "$base" in
        /tmp/wsm-xip-tests.*) rm -rf -- "$base" ;;
        *) exit 1 ;;
    esac
}
trap cleanup EXIT

mkdir -p "$base/mock/usr/libexec" "$base/mock/usr/sbin" "$base/mock/usr/bin" \
         "$base/home/Library/Caches/WSM/inbox" "$base/home/Library/Caches/WSM/icons" \
         "$base/Applications" "$base/external" "$base/nested"

export TEST_ROOT="$base"
export HOME="$base/home"
export WSM_NO_SUDO=1
export WSM_XIP_POLL_SEC=0.1
export WSM_APPLICATIONS_DIR="$base/Applications"
export PATH="$base/mock:$base/mock/usr/bin:$base/mock/usr/sbin:$PATH"

cat > "$base/mock/df" <<'MOCK'
#!/bin/sh
printf 'Filesystem 1024-blocks Used Available Capacity Mounted on\n/dev/disk3s5 200000000 50000000 %s 25%% /System/Volumes/Data\n' "${TEST_AVAIL_KB:-100000000}"
MOCK

cat > "$base/mock/ditto" <<'MOCK'
#!/bin/sh
echo "called $*" >> "$TEST_ROOT/ditto-calls"
# Support ditto -x -k <zip> <out> for nested zip test if needed
if [ "${1:-}" = "-x" ] && [ "${2:-}" = "-k" ]; then
    cp -R "$TEST_ROOT/zip-payload/"* "$4/" 2>/dev/null || true
    exit 0
fi
exit 0
MOCK

cat > "$base/mock/xip" <<'MOCK'
#!/bin/sh
echo "xip $*" >> "$TEST_ROOT/xip-calls"
[ "${1:-}" = "--expand" ] || exit 90
src="$2"
if [ "${XIP_FAIL_THIRD_PARTY:-0}" = 1 ]; then
    echo "xip: error: The archive \"${src}\" could not be expanded because it does not come from Apple." >&2
    exit 1
fi
if [ "${XIP_FAIL_CORRUPT:-0}" = 1 ]; then
    echo "xip: error: The archive is damaged or pbzx stream truncated." >&2
    exit 1
fi
sleep 0.2
app_name="${XIP_APP_NAME:-Xcode.app}"
mkdir -p "$PWD/$app_name/Contents/MacOS" "$PWD/$app_name/Contents/Resources" "$PWD/$app_name/Contents/Developer/usr/bin"
printf 'binary' > "$PWD/$app_name/Contents/MacOS/${app_name%.app}"
chmod +x "$PWD/$app_name/Contents/MacOS/${app_name%.app}"
printf 'icon' > "$PWD/$app_name/Contents/Resources/AppIcon.icns"
printf 'plist' > "$PWD/$app_name/Contents/Info.plist"
cat > "$PWD/$app_name/Contents/Developer/usr/bin/xcodebuild" <<'XB'
#!/bin/sh
echo "xcodebuild $*" >> "$TEST_ROOT/xcodebuild-calls"
exit 0
XB
chmod +x "$PWD/$app_name/Contents/Developer/usr/bin/xcodebuild"
MOCK

cat > "$base/mock/usr/libexec/PlistBuddy" <<'MOCK'
#!/bin/sh
plist="$3"
key="$2"
app_dir="$(dirname "$(dirname "$plist")")"
app_base="$(basename "$app_dir" .app)"
case "$key" in
    *CFBundleExecutable*) echo "$app_base" ;;
    *CFBundleIdentifier*)
        if [ "$app_base" = "Xcode" ]; then echo "com.apple.dt.Xcode"; else echo "com.apple.dt.$app_base"; fi ;;
    *CFBundleDisplayName*|*CFBundleName*) echo "$app_base" ;;
    *CFBundleShortVersionString*) echo "16.2" ;;
    *CFBundleIconFile*) echo "AppIcon.icns" ;;
    *) exit 1 ;;
esac
MOCK

cat > "$base/mock/lipo" <<'MOCK'
#!/bin/sh
echo "x86_64 arm64"
MOCK

cat > "$base/mock/codesign" <<'MOCK'
#!/bin/sh
exit 0
MOCK

cat > "$base/mock/xattr" <<'MOCK'
#!/bin/sh
exit 0
MOCK

cat > "$base/mock/usr/bin/sips" <<'MOCK'
#!/bin/sh
out=""
while [ "$#" -gt 0 ]; do
    if [ "$1" = "--out" ]; then out="$2"; shift 2; continue; fi
    shift
done
[ -n "$out" ] && printf 'PNG' > "$out"
exit 0
MOCK

cat > "$base/mock/xcode-select" <<'MOCK'
#!/bin/sh
exit 0
MOCK

cat > "$base/mock/usr/sbin/DevToolsSecurity" <<'MOCK'
#!/bin/sh
exit 0
MOCK

cat > "$base/mock/dseditgroup" <<'MOCK'
#!/bin/sh
exit 0
MOCK

# Replace /usr/libexec/PlistBuddy and /usr/bin/sips calls in wsm-install.sh? Wait: on Windows/MSYS,
# /usr/libexec/PlistBuddy doesn't exist, so only test executable mocks if /usr/libexec isn't shadowed;
# verify script syntax with `zsh -n` unconditionally and run full mocked flow on macOS/compatible PATH.
chmod +x "$base/mock/"* "$base/mock/usr/libexec/"* "$base/mock/usr/sbin/"* "$base/mock/usr/bin/"*

zsh -n "$script_abs" || { echo "FAIL: zsh syntax check failed" >&2; exit 1; }

# On hosts where /usr/libexec/PlistBuddy is hardcoded in wsm-install.sh and absent, skip runtime
# execution while still keeping syntax check strict; on macOS or test harnesses, run all 5 cases.
if [ ! -x /usr/libexec/PlistBuddy ]; then
    echo "PASS: zsh syntax check ok (skipping macOS-specific PlistBuddy runtime mock on this host)"
    exit 0
fi

# 1. Inbox .xip installation: moves .app without ditto, deletes inbox .xip, runs Xcode prep
inbox_xip="$HOME/Library/Caches/WSM/inbox/Xcode_16.2.xip"
printf 'xar!mockxipdata' > "$inbox_xip"
out1=$(zsh "$script_abs" "$inbox_xip" "$HOME/Library/Caches/WSM/icons" 2>"$base/err1") || { cat "$base/err1" >&2; exit 1; }
[ -d "$WSM_APPLICATIONS_DIR/Xcode.app" ] || { echo "FAIL: Xcode.app not installed" >&2; exit 1; }
[ ! -e "$inbox_xip" ] || { echo "FAIL: inbox xip was not removed" >&2; exit 1; }
[ ! -e "$base/ditto-calls" ] || { echo "FAIL: ditto was called for staged xip" >&2; exit 1; }
grep -q "APP com.apple.dt.Xcode" <<<"$out1" || { echo "FAIL: missing APP output" >&2; exit 1; }
grep -q "PROGRESS_KB " "$base/err1" || { echo "FAIL: missing PROGRESS_KB output" >&2; exit 1; }

# 2. Relative path outside inbox: succeeds and preserves original .xip
rel_xip="$base/external/CommandLineTools.xip"
printf 'xar!external' > "$rel_xip"
XIP_APP_NAME="CommandLineTools.app" zsh -c 'cd "$1" && zsh "$2" "./CommandLineTools.xip" "$3"' _ "$base/external" "$script_abs" "$HOME/Library/Caches/WSM/icons" >"$base/out2" 2>"$base/err2" || { cat "$base/err2" >&2; exit 1; }
[ -f "$rel_xip" ] || { echo "FAIL: external .xip was unexpectedly deleted" >&2; exit 1; }
[ -d "$WSM_APPLICATIONS_DIR/CommandLineTools.app" ] || { echo "FAIL: relative .xip app not installed" >&2; exit 1; }

# 3. Directory containing nested .xip
printf 'xar!nested' > "$base/nested/NestedTool.xip"
XIP_APP_NAME="NestedTool.app" zsh "$script_abs" "$base/nested" "$HOME/Library/Caches/WSM/icons" >"$base/out3" 2>"$base/err3" || { cat "$base/err3" >&2; exit 1; }
[ -d "$WSM_APPLICATIONS_DIR/NestedTool.app" ] || { echo "FAIL: nested .xip app not installed" >&2; exit 1; }

# 4. Non-Apple signature rejection
rm -f "$base/err4"
printf 'xar!thirdparty' > "$base/external/ThirdParty.xip"
if XIP_FAIL_THIRD_PARTY=1 zsh "$script_abs" "$base/external/ThirdParty.xip" "$HOME/Library/Caches/WSM/icons" >/dev/null 2>"$base/err4"; then
    echo "FAIL: third-party xip unexpectedly succeeded" >&2
    exit 1
fi
grep -q "ERROR only Apple-signed .xip archives are supported" "$base/err4" || { cat "$base/err4" >&2; exit 1; }

# 5. Insufficient guest disk space fails BEFORE invoking xip
rm -f "$base/xip-calls" "$base/err5"
if TEST_AVAIL_KB=1 zsh "$script_abs" "$base/external/ThirdParty.xip" "$HOME/Library/Caches/WSM/icons" >/dev/null 2>"$base/err5"; then
    echo "FAIL: low-space xip unexpectedly succeeded" >&2
    exit 1
fi
[ ! -e "$base/xip-calls" ] || { echo "FAIL: xip was called despite insufficient disk space" >&2; exit 1; }
grep -q "ERROR not enough free space in macOS" "$base/err5" || { cat "$base/err5" >&2; exit 1; }

echo "PASS: all 5 .xip guest installation checks passed"
