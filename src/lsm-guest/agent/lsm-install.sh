#!/bin/zsh
# Runs inside the macOS runtime (as the runtime user, passwordless sudo). Installs whatever Mac
# software is in <file>: .dmg (any layout, license prompts accepted), .pkg/.mpkg, .zip, .tar(.gz),
# or an .app bundle. Installing inside macOS keeps code signatures, symlinks and xattrs intact.
#
#   lsm-install.sh <file> <icon-dir>
#
# Output (stdout), one line per installed app:
#   APP <bundle id>\t<name>\t<version>\t<app path>\t<icon png>
# Progress/errors go to stderr as "STAGE <text>" / "ERROR <text>".
setopt NULL_GLOB
f="$1"; icons="${2:-$HOME/Library/Caches/LSM/icons}"
mkdir -p "$icons"
work=$(mktemp -d /tmp/lsm-install.XXXXXX)
marker="$work/.marker"; touch "$marker"; sleep 1
mounts=()
staged=()
active_backup=""
active_dst=""
cleanup() {
    if [[ -n "$active_backup" && -n "$active_dst" && ! -e "$active_dst" && ! -L "$active_dst" ]]; then
        sudo mv "$active_backup" "$active_dst" 2>/dev/null || true
    fi
    active_backup=""; active_dst=""
    for m in $mounts; do hdiutil detach "$m" -force -quiet 2>/dev/null; done
    for s in $staged; do
        if [[ -e "$s" || -L "$s" ]]; then sudo rm -rf "$s" 2>/dev/null; fi
    done
    rm -rf "$work"
}
trap cleanup EXIT
trap 'cleanup; exit 129' HUP
trap 'cleanup; exit 130' INT
trap 'cleanup; exit 143' TERM
stage() { echo "STAGE $*" >&2; }
fail() { echo "ERROR $*" >&2; exit 1; }

typeset -a installed

install_app() {             # copy an .app bundle into /Applications
    local src="$1" name="${1:t}" dst="/Applications/${1:t}"
    [[ "${src:A}" == "${dst:A}" ]] && return 0
    stage "Installing ${1:t:r}"
    # Copy into a sibling staging path first so a failed copy (corrupt archive, full disk)
    # leaves any previously installed version intact.
    local tmp="/Applications/.${name}.lsm-stage.$$.${RANDOM}"
    staged+=("$tmp")
    sudo rm -rf "$tmp"
    sudo ditto "$src" "$tmp" || fail "couldn't copy $name"
    sudo xattr -dr com.apple.quarantine "$tmp" 2>/dev/null
    local backup=""
    if [[ -e "$dst" || -L "$dst" ]]; then
        backup="/Applications/.${name}.lsm-prev.$$.${RANDOM}"
        sudo rm -rf "$backup"
        sudo mv "$dst" "$backup" || fail "couldn't replace $name"
        active_backup="$backup"
        active_dst="$dst"
    fi
    if ! sudo mv "$tmp" "$dst"; then
        if [[ -n "$backup" ]]; then
            if sudo mv "$backup" "$dst"; then
                active_backup=""; active_dst=""
            else
                active_backup=""; active_dst=""
                fail "couldn't move $name into /Applications (previous version kept at $backup)"
            fi
        fi
        fail "couldn't move $name into /Applications"
    fi
    active_backup=""; active_dst=""
    [[ -n "$backup" ]] && sudo rm -rf "$backup"
    installed+=("$dst")
}

install_pkg() {             # run Apple's installer on a package
    stage "Running installer for ${1:t:r}"
    sudo installer -pkg "$1" -target / >&2 || fail "the package installer failed for ${1:t}"
    # Apps the package created or replaced (in-place upgrades may update Contents/Info.plist
    # without changing the outer .app directory's ctime).
    for a in /Applications/*.app /Applications/*/*.app; do
        if [[ -n $(find "$a" -maxdepth 0 -cnewer "$marker" 2>/dev/null) ]] ||
           [[ -f "$a/Contents/Info.plist" && -n $(find "$a/Contents/Info.plist" -maxdepth 0 -cnewer "$marker" 2>/dev/null) ]]; then
            installed+=("$a")
        fi
    done
}

handle_dir() {              # install the apps (or else packages) found in a folder
    local d="$1" found=0
    for a in "$d"/*.app "$d"/*/*.app; do
        # Disk images carry a link to /Applications: never look through links, and never
        # treat something already in /Applications as the thing to install.
        [[ -L "$a" || -L "${a:h}" ]] && continue
        [[ "${a:A}" == /Applications/* ]] && continue
        install_app "$a"; found=1
    done
    (( found )) && return 0
    for p in "$d"/*.pkg "$d"/*.mpkg "$d"/*/*.pkg "$d"/*/*.mpkg; do
        [[ -L "$p" || -L "${p:h}" ]] && continue
        install_pkg "$p"; found=1
    done
    (( found )) && return 0
    for i in "$d"/*.dmg "$d"/*.zip; do handle_file "$i"; found=1; done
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
            local out="$work/zip${RANDOM}"; mkdir -p "$out"
            ditto -x -k "$x" "$out" || fail "the archive couldn't be unpacked"
            rm -rf "$out/__MACOSX"
            handle_dir "$out" ;;
        *.tar|*.tar.gz|*.tgz|*.tar.bz2|*.tar.xz)
            stage "Unpacking"
            local out="$work/tar${RANDOM}"; mkdir -p "$out"
            tar -xf "$x" -C "$out" || fail "the archive couldn't be unpacked"
            handle_dir "$out" ;;
        *) if [[ -d "$x" ]]; then handle_dir "$x"; else fail "this isn't a Mac app, disk image or package"; fi ;;
    esac
}

if [[ "$f" == --builtin ]]; then
    # An app that ships with macOS (Safari, TextEdit, …): nothing to copy, just report it.
    a="$2"; icons="${3:-$HOME/Library/Caches/LSM/icons}"; mkdir -p "$icons"
    [[ "$a" == /Applications/*.app || "$a" == /System/Applications/*.app || "$a" == /System/Applications/Utilities/*.app ]] \
        || fail "that isn't a built-in Mac app"
    [[ -d "$a" ]] || fail "${a:t:r} isn't part of this macOS"
    installed+=("$a")
else
    [[ -e "$f" ]] || fail "file not found"
    handle_file "$f"
fi
(( ${#installed} )) || fail "nothing was installed"

stage "Finishing"
for a in ${(u)installed}; do
    plist="$a/Contents/Info.plist"
    [[ -f "$plist" ]] || continue
    id=$(/usr/libexec/PlistBuddy -c "Print :CFBundleIdentifier" "$plist" 2>/dev/null)
    name=$(/usr/libexec/PlistBuddy -c "Print :CFBundleDisplayName" "$plist" 2>/dev/null)
    [[ -z "$name" ]] && name=$(/usr/libexec/PlistBuddy -c "Print :CFBundleName" "$plist" 2>/dev/null)
    [[ -z "$name" ]] && name="${a:t:r}"
    ver=$(/usr/libexec/PlistBuddy -c "Print :CFBundleShortVersionString" "$plist" 2>/dev/null)
    if [[ -z "$id" || ! "$id" =~ '^[A-Za-z0-9][A-Za-z0-9._-]*$' ]]; then
        echo "ERROR skipping ${a:t}: missing or invalid CFBundleIdentifier '$id'" >&2
        continue
    fi
    name="${name//$'\t'/ }"; name="${name//$'\r'/ }"; name="${name//$'\n'/ }"
    ver="${ver//$'\t'/ }"; ver="${ver//$'\r'/ }"; ver="${ver//$'\n'/ }"
    png="$icons/$id.png"
    # The icon exactly as Finder shows it (works for .icns and asset-catalog icons).
    # Resolve symlinks first so cryptex-linked apps (e.g. Safari) don't draw an alias arrow.
    osascript -l JavaScript - "$a" "$png" >/dev/null 2>&1 <<'JXA'
ObjC.import('AppKit');
function str(v) { return (v && !v.isNil()) ? ObjC.unwrap(v) : ''; }
function run(argv) {
  var real = str($.NSURL.fileURLWithPath(argv[0]).URLByResolvingSymlinksInPath.path) || argv[0];
  var img = $.NSWorkspace.sharedWorkspace.iconForFile(real);
  if (!img || img.isNil()) return;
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
    printf 'APP %s\t%s\t%s\t%s\t%s\n' "$id" "$name" "$ver" "${a//$'\t'/ }" "$png"
done
