#!/bin/zsh
# Runs inside the macOS runtime (as the runtime user, passwordless sudo). Installs whatever Mac
# software is in <file>: .dmg (any layout, license prompts accepted), .pkg/.mpkg, .xip, .zip,
# .tar(.gz), or an .app bundle. Installing inside macOS keeps code signatures, symlinks and xattrs intact.
#
#   wsm-install.sh <file> <icon-dir>
#
# Output (stdout), one line per installed app:
#   APP <bundle id>\t<name>\t<version>\t<app path>\t<icon png>
# Progress/errors go to stderr as "STAGE <text>" / "ERROR <text>".
setopt NULL_GLOB
f="$1"; icons="${2:-$HOME/Library/Caches/WSM/icons}"
mkdir -p "$icons"
work=$(mktemp -d /tmp/wsm-install.XXXXXX)
marker="$work/.marker"; touch "$marker"; sleep 1
APPS_DIR="${WSM_APPLICATIONS_DIR:-/Applications}"
run_root() { if [[ -n "$WSM_NO_SUDO" ]]; then "$@"; else sudo "$@"; fi }
mounts=()
stage_dirs=()
cleanup() {
    for m in $mounts; do hdiutil detach "$m" -force -quiet 2>/dev/null; done
    for s in $stage_dirs; do run_root rm -rf "$s" 2>/dev/null || rm -rf "$s" 2>/dev/null; done
    rm -rf "$work"
}
trap cleanup EXIT INT TERM
stage() { echo "STAGE $*" >&2; }
fail() { echo "ERROR $*" >&2; exit 1; }

make_stage_dir() {
    local d="$APPS_DIR/.wsm-staging.$$.${RANDOM}"
    if run_root mkdir -p "$d" 2>/dev/null && run_root chown "$(id -u):$(id -g)" "$d" 2>/dev/null; then
        stage_dirs+=("$d")
        REPLY="$d"
    else
        local fb="$work/stage${RANDOM}"
        mkdir -p "$fb"
        REPLY="$fb"
    fi
}

is_staged_path() {
    local p="${1:A}"
    [[ "$p" == "${work:A}"/* ]] && return 0
    for s in $stage_dirs; do
        [[ "$p" == "${s:A}"/* ]] && return 0
    done
    return 1
}

explain_xip_error() {
    local log_file="$1"
    local msg
    msg=$(cat "$log_file" 2>/dev/null)
    case "${msg:l}" in
        *"does not come from apple"*|*"not signed by apple"*|*"not from apple"*|*"apple-signed"*)
            echo "only Apple-signed .xip archives are supported (for example Xcode from developer.apple.com)" ;;
        *"expired"*|*"certificate"*|*"signature"*|*"trust"*)
            echo "the .xip archive's Apple signature could not be verified or has expired" ;;
        *"no space left"*|*"not enough space"*|*"enospc"*|*"disk full"*)
            echo "macOS ran out of free disk space while unpacking the .xip archive" ;;
        *"damaged"*|*"corrupt"*|*"truncated"*|*"unexpected end"*|*"pbzx"*|*"cpio"*|*"zlib"*|*"lzma"*)
            echo "the .xip archive appears incomplete or damaged; download it again and retry" ;;
        *)
            local last
            last=$(grep -v '^[[:space:]]*$' "$log_file" 2>/dev/null | tail -n 1 | tr '\t' ' ')
            if [[ -n "$last" ]]; then
                echo "couldn't unpack the .xip archive (${last})"
            else
                echo "the .xip archive couldn't be unpacked"
            fi ;;
    esac
}

typeset -a installed

# Make an installed app launchable in the runtime. Apps "appeared but never opened" when:
#  - quarantine flags survived (Gatekeeper then blocks the first open with a hidden prompt),
#  - the bundle came from Windows as a folder and lost its executable bits,
#  - its code signature no longer matched (patched or partially copied apps are killed at launch),
#  - it contains only Apple-silicon code, which this Intel runtime can't run.
fixup_app() {
    local a="$1" plist="$1/Contents/Info.plist" exe bin archs
    [[ -f "$plist" ]] || return 0
    run_root xattr -dr com.apple.quarantine "$a" 2>/dev/null
    run_root xattr -dr com.apple.provenance "$a" 2>/dev/null
    exe=$(/usr/libexec/PlistBuddy -c "Print :CFBundleExecutable" "$plist" 2>/dev/null)
    bin="$a/Contents/MacOS/$exe"
    [[ -n "$exe" && -f "$bin" ]] || return 0
    [[ -x "$bin" ]] || run_root chmod -R a+rX,u+w "$a" 2>/dev/null
    [[ -x "$bin" ]] || run_root chmod a+x "$a"/Contents/MacOS/* 2>/dev/null
    archs=$(lipo -archs "$bin" 2>/dev/null)
    if [[ -n "$archs" && "$archs" != *x86_64* ]]; then
        echo "ERROR ${a:t:r} is built only for Apple silicon Macs ($archs) and can't run in WSM" >&2
        return 2
    fi
    # Apple's own apps (Xcode: a 10 GB bundle whose deep check takes many minutes) are trusted
    # as shipped; others are checked and re-signed ad hoc only when their signature is broken.
    local bid=$(/usr/libexec/PlistBuddy -c "Print :CFBundleIdentifier" "$plist" 2>/dev/null)
    if [[ "$bid" != com.apple.* ]] && ! codesign --verify --deep --strict "$a" >/dev/null 2>&1; then
        stage "Repairing the signature of ${a:t:r}"
        run_root codesign --force --deep --sign - "$a" >/dev/null 2>&1 || true
    fi
    # Xcode: accept its license and install its first-launch components now. Otherwise the first
    # open shows a license sheet and an "Install additional components" prompt, which sat behind
    # other windows or ended with Xcode quitting.
    if [[ "$(/usr/libexec/PlistBuddy -c 'Print :CFBundleIdentifier' "$plist" 2>/dev/null)" == com.apple.dt.Xcode ]]; then
        stage "Preparing Xcode for its first launch"
        local dev="$a/Contents/Developer"
        run_root xcode-select -s "$dev" >/dev/null 2>&1
        run_root "$dev/usr/bin/xcodebuild" -license accept >/dev/null 2>&1
        run_root "$dev/usr/bin/xcodebuild" -runFirstLaunch >&2 2>&1 || true
        run_root /usr/sbin/DevToolsSecurity -enable >/dev/null 2>&1
        run_root dseditgroup -o edit -a wsm -t user _developer >/dev/null 2>&1
    fi
    # Register with Launch Services so `open -b <id>` finds it at once.
    /System/Library/Frameworks/CoreServices.framework/Frameworks/LaunchServices.framework/Support/lsregister -f "$a" >/dev/null 2>&1 &!
    return 0
}

install_app() {             # install an .app bundle into /Applications
    local src="$1" dst="$APPS_DIR/${1:t}"
    [[ "${src:A}" == "${dst:A}" ]] && return 0
    stage "Installing ${1:t:r}"
    run_root rm -rf "$dst"
    if is_staged_path "$src"; then
        run_root mv "$src" "$dst" 2>/dev/null || run_root cp -cR "$src" "$dst" 2>/dev/null || run_root ditto "$src" "$dst" || fail "couldn't install ${1:t}"
        rm -rf "$src" 2>/dev/null || run_root rm -rf "$src" 2>/dev/null || true
    else
        run_root ditto "$src" "$dst" || fail "couldn't copy ${1:t}"
    fi
    run_root xattr -dr com.apple.quarantine "$dst" 2>/dev/null
    installed+=("$dst")
}

install_pkg() {             # run Apple's installer on a package
    stage "Running installer for ${1:t:r}"
    run_root installer -pkg "$1" -target / >&2 || fail "the package installer failed for ${1:t}"
    # Apps the package created or replaced.
    for a in "$APPS_DIR"/*.app "$APPS_DIR"/*/*.app; do
        [[ -n $(find "$a" -maxdepth 0 -cnewer "$marker" 2>/dev/null) ]] && installed+=("$a")
    done
}

handle_dir() {              # install the apps (or else packages) found in a folder
    local d="$1" found=0
    for a in "$d"/*.app "$d"/*/*.app; do
        # Disk images carry a link to /Applications: never look through links, and never
        # treat something already in /Applications as the thing to install.
        [[ -L "$a" || -L "${a:h}" ]] && continue
        [[ "${a:A}" == "${APPS_DIR:A}"/* ]] && continue
        install_app "$a"; found=1
    done
    (( found )) && return 0
    for p in "$d"/*.pkg "$d"/*.mpkg "$d"/*/*.pkg "$d"/*/*.mpkg; do
        [[ -L "$p" || -L "${p:h}" ]] && continue
        install_pkg "$p"; found=1
    done
    (( found )) && return 0
    for i in "$d"/*.dmg "$d"/*.zip "$d"/*.xip; do handle_file "$i"; found=1; done
    (( found )) || fail "no Mac app was found inside"
}

handle_file() {
    local x="$1"
    case "${x:l}" in
        *.app|*.app/)  install_app "${x%/}" ;;
        *.pkg|*.mpkg)  install_pkg "$x" ;;
        *.dmg)
            stage "Opening disk image"
            local mp="$work/mnt${#mounts}"
            mkdir -p "$mp"
            yes | hdiutil attach -nobrowse -readonly -noautoopen -noverify -mountpoint "$mp" "$x" >/dev/null 2>&1 \
                || fail "the disk image couldn't be opened"
            mounts+=("$mp")
            handle_dir "$mp" ;;
        *.zip)
            stage "Unpacking"
            make_stage_dir; local out="$REPLY"
            ditto -x -k "$x" "$out" || fail "the archive couldn't be unpacked"
            rm -rf "$out/__MACOSX"
            handle_dir "$out" ;;
        *.xip)
            # Apple's signed archives (Xcode from developer.apple.com). Expanding Xcode takes a
            # while and needs ~2.5x the archive's size free once the .xip is inside the guest.
            local abs_x="${x:A}"
            [[ -f "$abs_x" ]] || fail "the .xip archive couldn't be found"
            local xip_bytes xip_kb avail_kb need_kb
            xip_bytes=$(stat -f %z "$abs_x" 2>/dev/null || wc -c < "$abs_x" 2>/dev/null | tr -d ' ')
            xip_kb=$(( (${xip_bytes:-0} + 1023) / 1024 ))
            avail_kb=$(df -Pk "$APPS_DIR" 2>/dev/null | awk 'NR>1 { for (i=3; i<=NF; i++) if ($i ~ /%$/) print $(i-1) }' | tail -n 1)
            need_kb=$(( xip_kb * 5 / 2 + 524288 ))
            if [[ -n "$avail_kb" && "$xip_kb" -gt 0 && "$avail_kb" -lt "$need_kb" ]]; then
                local need_gb avail_gb
                need_gb=$(awk -v k="$need_kb" 'BEGIN { printf "%.1f", k / 1048576.0 }')
                avail_gb=$(awk -v k="$avail_kb" 'BEGIN { printf "%.1f", k / 1048576.0 }')
                fail "not enough free space in macOS to unpack ${x:t} (needs about ${need_gb} GB free, ${avail_gb} GB available)"
            fi
            make_stage_dir; local out="$REPLY"
            local xip_log="$work/xip-${RANDOM}.log"
            stage "Verifying and unpacking ${x:t:r} (this can take a while)"
            ( cd "$out" && xip --expand "$abs_x" >"$xip_log" 2>&1 ) &
            local xip_pid=$!
            while kill -0 "$xip_pid" 2>/dev/null; do
                sleep "${WSM_XIP_POLL_SEC:-3}"
                kill -0 "$xip_pid" 2>/dev/null || break
                local used_kb=$(du -sk "$out" 2>/dev/null | awk '{print $1}')
                if [[ -n "$used_kb" && "$used_kb" -gt 0 ]]; then
                    echo "PROGRESS_KB $used_kb $xip_kb" >&2
                    if [[ "$used_kb" -ge 65536 ]]; then
                        local gb=$(awk -v k="$used_kb" 'BEGIN { printf "%.1f", k / 1048576.0 }')
                        stage "Unpacking ${x:t:r} (${gb} GB unpacked)"
                    fi
                fi
            done
            wait "$xip_pid"
            local xip_rc=$?
            if (( xip_rc != 0 )); then
                cat "$xip_log" >&2
                fail "$(explain_xip_error "$xip_log")"
            fi
            if [[ "$abs_x" == "$HOME/Library/Caches/WSM/inbox/"* || "$abs_x" == "${work:A}"/* ]]; then
                rm -f "$abs_x"
            fi
            handle_dir "$out" ;;
        *.tar|*.tar.gz|*.tgz|*.tar.bz2|*.tar.xz)
            stage "Unpacking"
            make_stage_dir; local out="$REPLY"
            tar -xf "$x" -C "$out" || fail "the archive couldn't be unpacked"
            handle_dir "$out" ;;
        *) if [[ -d "$x" ]]; then handle_dir "$x"; else fail "this isn't a Mac app, disk image or package"; fi ;;
    esac
}

if [[ "$f" == --builtin ]]; then
    # An app that ships with macOS (Safari, TextEdit, …): nothing to copy, just report it.
    a="$2"; icons="${3:-$HOME/Library/Caches/WSM/icons}"; mkdir -p "$icons"
    [[ "$a" == /Applications/*.app || "$a" == /System/Applications/*.app || "$a" == /System/Applications/Utilities/*.app || "$a" == /System/Library/CoreServices/Finder.app ]] \
        || fail "that isn't a built-in Mac app"
    [[ -d "$a" ]] || fail "${a:t:r} isn't part of this macOS"
    installed+=("$a")
else
    [[ -e "$f" ]] || fail "file not found"
    handle_file "$f"
fi
(( ${#installed} )) || fail "nothing was installed"

stage "Finishing"
typeset -a runnable
for a in ${(u)installed}; do
    if [[ "$f" != --builtin ]]; then
        fixup_app "$a" || continue
    fi
    runnable+=("$a")
done
(( ${#runnable} )) || fail "the installed app can't run on this Intel-based macOS runtime"
for a in ${runnable}; do
    plist="$a/Contents/Info.plist"
    [[ -f "$plist" ]] || continue
    id=$(/usr/libexec/PlistBuddy -c "Print :CFBundleIdentifier" "$plist" 2>/dev/null)
    name=$(/usr/libexec/PlistBuddy -c "Print :CFBundleDisplayName" "$plist" 2>/dev/null)
    [[ -z "$name" ]] && name=$(/usr/libexec/PlistBuddy -c "Print :CFBundleName" "$plist" 2>/dev/null)
    [[ -z "$name" ]] && name="${a:t:r}"
    ver=$(/usr/libexec/PlistBuddy -c "Print :CFBundleShortVersionString" "$plist" 2>/dev/null)
    [[ -z "$id" ]] && continue
    png="$icons/$id.png"
    # Prefer an app's own .icns: sips does not need a fully started graphical session.
    iconfile=$(/usr/libexec/PlistBuddy -c 'Print :CFBundleIconFile' "$plist" 2>/dev/null)
    [[ -n "$iconfile" && "$iconfile" != *.icns ]] && iconfile="$iconfile.icns"
    [[ -n "$iconfile" && -f "$a/Contents/Resources/$iconfile" ]] && \
        /usr/bin/sips -s format png "$a/Contents/Resources/$iconfile" --out "$png" >/dev/null 2>&1 || true
    # Fall back to Finder's icon for apps using asset catalogs.
    if [[ ! -s "$png" ]]; then
    osascript -l JavaScript - "$a" "$png" >/dev/null 2>&1 <<'JXA' &
ObjC.import('AppKit');
function run(argv) {
  var img = $.NSWorkspace.sharedWorkspace.iconForFile(argv[0]);
  img.setSize($.NSMakeSize(256, 256));
  var rep = $.NSBitmapImageRep.alloc.initWithBitmapDataPlanesPixelsWidePixelsHighBitsPerSampleSamplesPerPixelHasAlphaIsPlanarColorSpaceNameBytesPerRowBitsPerPixel(
    null, 256, 256, 8, 4, true, false, "NSCalibratedRGBColorSpace", 0, 0);
  $.NSGraphicsContext.saveGraphicsState;
  $.NSGraphicsContext.setCurrentContext($.NSGraphicsContext.graphicsContextWithBitmapImageRep(rep));
  img.drawInRectFromRectOperationFraction($.NSMakeRect(0, 0, 256, 256), $.NSZeroRect, 2, 1.0);
  $.NSGraphicsContext.restoreGraphicsState;
  rep.representationUsingTypeProperties(4, $()).writeToFileAtomically(argv[1], true);
}
JXA
    # AppKit may hang during a fresh macOS login. A missing icon must not block app registration.
    icon_pid=$!
    ( sleep 30; kill "$icon_pid" 2>/dev/null ) &
    icon_watchdog=$!
    wait "$icon_pid" 2>/dev/null || true
    kill "$icon_watchdog" 2>/dev/null || true
    wait "$icon_watchdog" 2>/dev/null || true
    fi
    printf 'APP %s\t%s\t%s\t%s\t%s\n' "$id" "$name" "$ver" "$a" "$png"
done
