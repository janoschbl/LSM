#!/usr/bin/env bash
# Check one candidate directory (archive, .deb, .rpm, AppImage, SHA256SUMS) in a
# distro container. Runs as root, needs no KVM, GPU, or FUSE.
set -euo pipefail
export DEBIAN_FRONTEND=noninteractive LC_ALL=C

candidate=$(cd -- "${1:?Usage: smoke.sh CANDIDATE_DIRECTORY}" && pwd -P)
scratch=$(mktemp -d)
trap 'rm -rf -- "$scratch"' EXIT
(cd -- "$candidate" && sha256sum --strict -c SHA256SUMS)
expect_one() { # glob description
    # shellcheck disable=SC2206 # $1 is a glob on purpose.
    local matches=("$candidate"/$1)
    [[ ${#matches[@]} == 1 && -f ${matches[0]} ]] || { echo "Expected one $2, found: ${matches[*]}" >&2; exit 1; }
    printf '%s\n' "${matches[0]}"
}
deb=$(expect_one 'lsm_*_amd64.deb' .deb)
rpm=$(expect_one 'lsm-*.x86_64.rpm' .rpm)
appimage=$(expect_one 'LSM-*-x86_64.AppImage' AppImage)
version=${appimage##*/LSM-}
version=${version%-x86_64.AppImage}
# Every file in the directory must be covered by SHA256SUMS.
for file in "$candidate"/*; do
    [[ ${file##*/} == SHA256SUMS ]] || grep -Fq "  ${file##*/}" "$candidate/SHA256SUMS"
done

if command -v dnf >/dev/null; then pm=dnf; else pm=apt; fi
if ! command -v tar >/dev/null || ! command -v gzip >/dev/null; then
    if [[ $pm == dnf ]]; then dnf install -y tar gzip; else apt-get update && apt-get install -y --no-install-recommends tar gzip; fi
fi

# Run lsm with an isolated home and a fake reims-ctl, and check what doctor finds.
check_lsm() { # lsm_executable expected_guest_dir
    local lsm=$1 guest=$2 status=0 doctor
    "$lsm" --help | grep -F 'Linux Subsystem for macOS'
    [[ $("$lsm" --version) == "lsm $version" ]]
    local env=(env -u LSM_ROOT -u WSM_ROOT -u LSM_GUEST_DIR -u WSM_GUEST_DIR
        HOME="$scratch/home" XDG_DATA_HOME="$scratch/data" XDG_RUNTIME_DIR="$scratch/session"
        REIMS_CTL="$scratch/test-reims-ctl")
    mkdir -p "$scratch/home" "$scratch/session"
    # shellcheck disable=SC2016
    printf '#!/bin/sh\ncase "$1" in --version|doctor) exit 0;; *) exit 99;; esac\n' > "$scratch/test-reims-ctl"
    chmod +x "$scratch/test-reims-ctl"
    doctor=$("${env[@]}" "$lsm" doctor) || status=$?
    printf '%s\n' "$doctor"
    [[ $status == 1 ]] # No KVM or udmabuf in this container.
    grep -Fq "ok    reims-ctl ($scratch/test-reims-ctl)" <<< "$doctor"
    grep -Fq "ok    guest scripts ($guest)" <<< "$doctor"
    # `lsm mount` silently falls back to TCP when its helper is not packaged.
    [[ -x ${guest%/lsm-guest}/lsm-vsock-sftp && -x ${guest%/lsm-guest}/lsm-prepare.sh ]]
    "${env[@]}" "$lsm" desktop com.apple.Safari 'Safari'
    grep -Fq ' open com.apple.Safari' "$scratch/data/applications/lsm-com.apple.Safari.desktop"
    if "${env[@]}" "$lsm" desktop '../escape' 2>/dev/null; then echo 'desktop accepted a path' >&2; exit 1; fi
    rm -rf "$scratch/data"
}

# The LSM app: it links GTK 4, and every symbol it uses must exist in this distro's GTK.
check_launcher() { # launcher_executable
    local launcher=$1 deps
    deps=$(ldd "$launcher")
    printf '%s\n' "$deps" | grep -E 'gtk|not found' || true
    [[ $deps != *'not found'* && $deps == *'libgtk-4.so.1'* ]]
    [[ $(LD_BIND_NOW=1 "$launcher" --version) == "lsm-launcher $version" ]]
}

# How a Mac app becomes a normal program, per desktop, in an isolated home.
check_integration() { # lsm_executable
    local lsm=$1 h="$scratch/integration"
    rm -rf "$h"
    mkdir -p "$h/home/Desktop" "$h/config/hypr" "$h/data"
    local env=(env -u LSM_ROOT -u WSM_ROOT -u HYPRLAND_INSTANCE_SIGNATURE HOME="$h/home" XDG_CONFIG_HOME="$h/config"
        XDG_DATA_HOME="$h/data" XDG_RUNTIME_DIR="$scratch/session")
    local entry="$h/data/applications/lsm-com.apple.Safari.desktop" icon="$h/home/Desktop/lsm-com.apple.Safari.desktop"
    "${env[@]}" XDG_CURRENT_DESKTOP=GNOME "$lsm" integration | tee "$h/out"
    grep -Fq 'desktop: GNOME' "$h/out"
    "${env[@]}" XDG_CURRENT_DESKTOP=GNOME "$lsm" app com.apple.Safari menu on
    grep -Fxq 'X-LSM-Bundle=com.apple.Safari' "$entry"
    "${env[@]}" XDG_CURRENT_DESKTOP=GNOME "$lsm" app com.apple.Safari login on
    grep -q '^Exec=.* run com.apple.Safari$' "$h/config/autostart/lsm.desktop"
    "${env[@]}" XDG_CURRENT_DESKTOP=GNOME "$lsm" app com.apple.Safari login off
    [[ ! -e $h/config/autostart/lsm.desktop ]]
    "${env[@]}" XDG_CURRENT_DESKTOP=GNOME "$lsm" config start-at-login yes
    grep -q '^Exec=.* run$' "$h/config/autostart/lsm.desktop"
    # KDE shows launchers on the desktop; they must be executable.
    "${env[@]}" XDG_CURRENT_DESKTOP=KDE "$lsm" app com.apple.Safari desktop on
    [[ -x $icon ]]
    # Taking the app out of the menu takes its desktop launcher too.
    "${env[@]}" XDG_CURRENT_DESKTOP=KDE "$lsm" app com.apple.Safari menu off
    [[ ! -e $entry && ! -e $icon ]]
    # Hyprland on hyprland.conf without a systemd user session: shortcut and login start in lsm.conf.
    printf 'monitor = , preferred, auto, 1\n' > "$h/config/hypr/hyprland.conf"
    "${env[@]}" XDG_CURRENT_DESKTOP=Hyprland "$lsm" app com.apple.Safari login on
    "${env[@]}" XDG_CURRENT_DESKTOP=Hyprland "$lsm" app com.apple.Safari shortcut 'super+alt+s'
    "${env[@]}" XDG_CURRENT_DESKTOP=Hyprland "$lsm" app com.apple.Safari shortcut 'SUPER + ALT + S'
    cat "$h/config/hypr/lsm.conf"
    [[ $(grep -c 'lsm.conf' "$h/config/hypr/hyprland.conf") == 1 ]]
    grep -Fxq "source = $h/config/hypr/lsm.conf" "$h/config/hypr/hyprland.conf"
    grep -q '^bindd = SUPER ALT, S, com.apple.Safari (macOS), exec, .* open com.apple.Safari$' "$h/config/hypr/lsm.conf"
    grep -q '^exec-once = .* run com.apple.Safari$' "$h/config/hypr/lsm.conf"
    if "${env[@]}" XDG_CURRENT_DESKTOP=Hyprland "$lsm" app com.apple.Safari shortcut banana 2>/dev/null; then
        echo 'shortcut accepted a key without a modifier' >&2; exit 1
    fi
    if "${env[@]}" "$lsm" app '../escape' menu on 2>/dev/null; then echo 'app accepted a path' >&2; exit 1; fi
    rm -rf "$h"
}

echo '== archive'
root="$scratch/relocated archive/LSM-linux-x86_64"
mkdir -p "$(dirname -- "$root")"
tar -xzf "$candidate/LSM-linux-x86_64.tar.gz" -C "$(dirname -- "$root")"
bash "$root/runtime-deps.sh" --install
dependencies=$(ldd "$root/bin/lsm")
printf '%s\n' "$dependencies"
[[ $dependencies != *'not found'* && $dependencies != *'libSDL'* ]]
ssh -V
check_lsm "$root/bin/lsm" "$root/share/lsm/lsm-guest"
check_launcher "$root/bin/lsm-launcher"
check_integration "$root/bin/lsm"

echo '== installer (.run)'
installer=$(expect_one 'LSM-Installer-*-x86_64.run' installer)
install -m 755 "$installer" "$scratch/installer.run"
ihome="$scratch/installer-home"
mkdir -p "$ihome"
ienv=(env -u LSM_ROOT -u WSM_ROOT HOME="$ihome" XDG_DATA_HOME="$ihome/.local/share" REIMS_CTL="$scratch/test-reims-ctl")
"${ienv[@]}" "$scratch/installer.run" --no-launch < /dev/null
[[ $("$ihome/.local/bin/lsm" --version) == "lsm $version" ]]
[[ $("$ihome/.local/bin/lsm-launcher" --version) == "lsm-launcher $version" ]]
grep -Fxq "Exec=\"$ihome/.local/share/lsm-app/bin/lsm-launcher\" %F" "$ihome/.local/share/applications/io.github.janoschbl.LSM.desktop"
# lsm prepare finds its script, and stops at once when Reims is already there.
"${ienv[@]}" "$ihome/.local/bin/lsm" prepare | grep -F 'already installed'
# Without Reims, a kernel older than 7.2 stops it before anything is installed.
if [[ $(uname -r | cut -d. -f1) -lt 7 ]]; then
    if "${ienv[@]}" REIMS_CTL=/nonexistent PATH=/usr/bin:/bin "$ihome/.local/bin/lsm" prepare; then echo 'prepare ran on an old kernel' >&2; exit 1; fi
    grep -Fq 'state=failed' "$ihome/.local/share/lsm/prepare-status"
fi
"${ienv[@]}" "$scratch/installer.run" --uninstall
[[ ! -e $ihome/.local/bin/lsm && ! -e $ihome/.local/share/lsm-app ]]
rm -rf "$ihome"

echo '== AppImage (extracted, containers have no FUSE)'
# Downloads lose the executable bit (artifacts and release assets alike), as for users.
install -m 755 "$appimage" "$scratch/lsm.AppImage"
(cd -- "$scratch" && ./lsm.AppImage --appimage-extract >/dev/null)
check_lsm "$scratch/squashfs-root/AppRun" "$scratch/squashfs-root/usr/share/lsm/lsm-guest"
check_launcher "$scratch/squashfs-root/usr/bin/lsm-launcher"
grep -Fxq 'Exec=lsm-launcher %F' "$scratch/squashfs-root/io.github.janoschbl.LSM.desktop"
rm -rf "$scratch/squashfs-root"

echo "== native package ($pm)"
if [[ $pm == dnf ]]; then
    dnf install -y "$rpm"
    rpm -V lsm
else
    apt-get install -y "$deb"
    dpkg --verify lsm
fi
[[ $(readlink -f "$(command -v lsm)") == /usr/bin/lsm ]] # Fedora links /usr/sbin to /usr/bin.
check_lsm /usr/bin/lsm /usr/share/lsm/lsm-guest
check_launcher /usr/bin/lsm-launcher
check_integration /usr/bin/lsm
grep -Fxq 'Exec=/usr/bin/lsm-launcher %F' /usr/share/applications/io.github.janoschbl.LSM.desktop
[[ -f /usr/share/metainfo/io.github.janoschbl.LSM.metainfo.xml ]]
if [[ $pm == dnf ]]; then dnf remove -y lsm; else apt-get purge -y lsm; fi
[[ ! -e /usr/bin/lsm && ! -e /usr/bin/lsm-launcher && ! -e /usr/share/lsm ]]
echo "smoke passed for $version"
