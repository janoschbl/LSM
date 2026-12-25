#!/usr/bin/env bash
# Gets this PC ready to run macOS: installs or upgrades Reims (reims-ctl and its QEMU), with the
# admin password asked in a window instead of a terminal. Run by `lsm prepare` and by the LSM app.
# Safe to run again: it picks up where it stopped, and does nothing once Reims is installed unless
# `--upgrade` (or `--prebuilt`) is passed.
#
# Writes $LSM_ROOT/prepare-status (state=running|done|failed, step, text) for the LSM app and
# its output to the terminal, or to $LSM_ROOT/prepare.log when the app started it.
set -euo pipefail

root=${LSM_ROOT:-${XDG_DATA_HOME:-$HOME/.local/share}/lsm}
status=$root/prepare-status
checkout=$root/reims-vgpu

# The Reims commit LSM was tested against. Kept as the default for `lsm prepare`.
# Set REIMS_REF=... or REIMS_REPO=... to build a custom commit or fork from source.
default_ref=eadc8b4a0d8b790918fba59dc487578bb18943f3
default_repo=https://github.com/steelbrain/reims-vgpu
ref=${REIMS_REF:-$default_ref}
repo=${REIMS_REPO:-$default_repo}

# Pinned prebuilt release tag and SHA-256 for opt-in `lsm prepare --prebuilt` (and for default
# `lsm prepare` once `default_ref` is updated to match `pinned_prebuilt_ref`).
pinned_prebuilt_tag=2026-12-22.6f5b0c8
pinned_prebuilt_ref=6f5b0c81a8ef8debab47c51e31020919720f5bc6
pinned_prebuilt_sha256_x86_64=3a6dc8f8d5a0466b095e6a576d025b638ada4b341fcca3642f85fe0fe78351bb
releases_api=${REIMS_RELEASES_API:-https://api.github.com/repos/steelbrain/reims-vgpu/releases}

mkdir -p "$root"

reims_ctl() {
    if [[ -n ${REIMS_CTL:-} && -x $REIMS_CTL ]]; then printf '%s\n' "$REIMS_CTL"; return 0; fi
    local c
    for c in "$HOME/.local/bin/reims-ctl" "$HOME/.cargo/bin/reims-ctl"; do
        [[ -x $c ]] && { printf '%s\n' "$c"; return 0; }
    done
    c=$(command -v reims-ctl 2>/dev/null || true)
    [[ -n $c ]] && printf '%s\n' "$c"
}

upgrade=0
prebuilt=0
for arg in "$@"; do
    case "$arg" in
        --check)
            reims_ctl >/dev/null
            exit $?
            ;;
        --prebuilt)
            prebuilt=1
            ;;
        --upgrade|--force)
            upgrade=1
            ;;
        -h|--help)
            echo "Usage: lsm-prepare.sh [--check | --prebuilt | --upgrade]"
            exit 0
            ;;
        *)
            echo "error: unknown option: $arg" >&2
            exit 2
            ;;
    esac
done

state() { # state step text
    printf 'state=%s\npid=%s\nstep=%s\ntext=%s\n' "$1" "$$" "$2" "$3" > "$status.tmp" && mv "$status.tmp" "$status"
}
step=0 last=
fail() { last=$*; echo "error: $*" >&2; exit 1; }
shim=
cleanup() {
    local rc=$?
    [[ -n $shim ]] && rm -rf -- "$shim"
    [[ $rc == 0 ]] || state failed "$step" "${last:-Stopped}"
}
trap cleanup EXIT

if (( ! upgrade && ! prebuilt )) && [[ -z ${REIMS_TAG:-} ]] && reims_ctl >/dev/null; then
    state done 3 "Reims is installed"
    echo "Reims is already installed: $(reims_ctl)"
    exit 0
fi

# Reims refuses to start a VM below Linux 7.2. Say so now, not after a long build.
kernel=$(uname -r)
if [[ ${LSM_SKIP_KERNEL_CHECK:-} != 1 ]]; then
    IFS=. read -r kmaj kmin _ <<< "$kernel"
    kmin=${kmin%%[!0-9]*}
    if (( kmaj < 7 || (kmaj == 7 && kmin < 2) )); then
        step=1; fail "This PC runs Linux $kernel. macOS needs Linux 7.2 or newer. Update the kernel, restart, and open LSM again."
    fi
fi

# Without a terminal, sudo asks through a small window of the LSM app. Reims's installer calls
# plain `sudo`, so a shim first in PATH adds -A.
setup_sudo_shim() {
    [[ -n $shim ]] && return 0
    shim=$(mktemp -d)
    local real_sudo askpass
    real_sudo=$(command -v sudo || true)
    [[ -n $real_sudo || $EUID == 0 ]] || { step=1; fail "sudo is missing. Install it, or run this as root."; }
    if [[ ! -t 0 && $EUID != 0 ]]; then
        askpass=${LSM_ASKPASS:-$(command -v lsm-launcher || true)}
        [[ -n $askpass ]] || { step=1; fail "No window to ask for your password. Run lsm prepare in a terminal."; }
        cat > "$shim/askpass" <<EOF
#!/bin/sh
exec "$askpass" --askpass "\$@"
EOF
        cat > "$shim/sudo" <<EOF
#!/bin/sh
exec "$real_sudo" -A "\$@"
EOF
        chmod +x "$shim/askpass" "$shim/sudo"
        export SUDO_ASKPASS=$shim/askpass PATH=$shim:$PATH
    fi
}

run_root() {
    if (( EUID == 0 )); then
        "$@"
    else
        setup_sudo_shim
        sudo "$@"
    fi
}

install_pkg_list() {
    local missing=() resolved=() cands=() p cand found chosen candidate distro_id="" distro_like=""
    local IFS_SAVE=$IFS
    if [[ -r /etc/os-release ]]; then
        distro_id=$(. /etc/os-release && echo "${ID:-}")
        distro_like=$(. /etc/os-release && echo "${ID_LIKE:-}")
    fi
    case " $distro_id $distro_like " in
        *" debian "*|*" ubuntu "*)
            for p in "$@"; do
                found=0
                IFS='|' read -r -a cands <<< "$p"
                for cand in "${cands[@]}"; do
                    if dpkg-query -W -f='${Status}' "$cand" 2>/dev/null | grep -q 'install ok installed'; then
                        found=1
                        break
                    fi
                done
                (( found )) || missing+=("$p")
            done
            if (( ${#missing[@]} )); then
                run_root apt-get update || return 1
                for p in "${missing[@]}"; do
                    IFS='|' read -r -a cands <<< "$p"
                    if (( ${#cands[@]} == 1 )); then
                        chosen=${cands[0]}
                    else
                        chosen=${cands[${#cands[@]}-1]}
                        for cand in "${cands[@]}"; do
                            candidate=$(apt-cache policy "$cand" 2>/dev/null | awk '/^[[:space:]]*Candidate:/ { print $2; exit }' || true)
                            if [[ -n $candidate && $candidate != "(none)" ]]; then
                                chosen=$cand
                                break
                            fi
                        done
                    fi
                    resolved+=("$chosen")
                done
                run_root apt-get install -y "${resolved[@]}" || return 1
            fi
            ;;
        *" fedora "*)
            for p in "$@"; do
                rpm -q --whatprovides "$p" >/dev/null 2>&1 || missing+=("$p")
            done
            if (( ${#missing[@]} )); then
                run_root dnf install -y "${missing[@]}" || return 1
            fi
            ;;
        *" arch "*|*" cachyos "*)
            for p in "$@"; do
                pacman -Qq "$p" >/dev/null 2>&1 || pacman -Qqg "$p" >/dev/null 2>&1 || missing+=("$p")
            done
            if (( ${#missing[@]} )); then
                run_root pacman -S --needed --noconfirm "${missing[@]}" || return 1
            fi
            ;;
    esac
    IFS=$IFS_SAVE
    return 0
}

# Runtime libraries and host setup matching Reims's scripts/install-ctl.sh --yes for Linux.
setup_prebuilt_host() {
    [[ ${LSM_SKIP_HOST_SETUP:-} == 1 ]] && return 0
    local distro_id="" distro_like=""
    if [[ -r /etc/os-release ]]; then
        distro_id=$(. /etc/os-release && echo "${ID:-}")
        distro_like=$(. /etc/os-release && echo "${ID_LIKE:-}")
    fi
    step=3; last="Checking Reims runtime libraries and host setup"; state running 3 "$last"
    case " $distro_id $distro_like " in
        *" debian "*|*" ubuntu "*)
            install_pkg_list curl ca-certificates "libglib2.0-0t64|libglib2.0-0" libpixman-1-0 libslirp0 zlib1g libfdt1 \
                "libpipewire-0.3-0t64|libpipewire-0.3-0" libpulse0 "libasound2t64|libasound2" libusb-1.0-0 libspice-server1 \
                "libgnutls30t64|libgnutls30" libzstd1 libvulkan1 vulkan-tools libx11-6 libxext6 libxrandr2 libxcursor1 \
                libxi6 libxfixes3 libxss1 libxtst6 libxkbcommon0 libwayland-client0 libdecor-0-0 libegl1 libgl1 \
                libdrm2 libgbm1 libdbus-1-3 libudev1 "libgtk-3-0t64|libgtk-3-0" || {
                last="Failed to install Reims runtime libraries"
                return 1
            }
            ;;
        *" fedora "*)
            install_pkg_list curl ca-certificates glib2 pixman libslirp zlib libfdt pipewire-libs \
                pulseaudio-libs alsa-lib libusb1 spice-server gnutls libzstd vulkan-loader vulkan-tools \
                libX11 libXext libXrandr libXcursor libXi libXfixes libXScrnSaver libXtst \
                libxkbcommon libwayland-client libdecor libglvnd-egl libglvnd-glx libdrm mesa-libgbm \
                dbus-libs systemd-libs gtk3 || {
                last="Failed to install Reims runtime libraries"
                return 1
            }
            ;;
        *" arch "*|*" cachyos "*)
            install_pkg_list curl ca-certificates glib2 pixman libslirp zlib dtc pipewire libpulse \
                alsa-lib libusb spice gnutls zstd vulkan-icd-loader vulkan-tools libx11 libxext libxrandr \
                libxcursor libxi libxfixes libxss libxtst libxkbcommon wayland libdecor mesa libdrm \
                dbus systemd-libs gtk3 || {
                last="Failed to install Reims runtime libraries"
                return 1
            }
            ;;
        *)
            echo "note: $distro_id is neither Debian/Ubuntu, Fedora nor Arch/CachyOS; ensure QEMU/Vulkan runtime libraries are installed."
            ;;
    esac

    [[ ${REIMS_INSTALL_SKIP_HOST_CHECKS:-} == 1 ]] && return 0

    if [[ ! -r /dev/kvm || ! -w /dev/kvm ]]; then
        echo "warning: /dev/kvm is not usable by you; enable virtualization and join the kvm group (sudo usermod -aG kvm \$USER)." >&2
    fi
    local udmabuf=0 group=""
    if [[ ! -e /dev/udmabuf ]]; then
        echo "warning: /dev/udmabuf is missing; load it with sudo modprobe udmabuf and add udmabuf to /etc/modules-load.d." >&2
    else
        group=$(stat -c %G /dev/udmabuf 2>/dev/null || echo root)
        if [[ -r /dev/udmabuf && -w /dev/udmabuf ]]; then
            udmabuf=1
        elif [[ $group == root ]]; then
            echo "warning: only root can open /dev/udmabuf; add a udev rule giving udmabuf to the kvm group (MODE=\"0660\")." >&2
        else
            run_root usermod -aG "$group" "$USER" || echo "warning: could not add $USER to $group" >&2
            echo "Added $USER to $group for /dev/udmabuf (log out and back in for it to take effect)."
        fi
    fi

    local maps vm_mib want raise
    maps=$(cat /proc/sys/vm/max_map_count 2>/dev/null || echo 0)
    vm_mib=$(( $(awk '/^MemTotal:/ { print $2 }' /proc/meminfo 2>/dev/null || echo 8388608) / 2 / 1048576 * 1024 ))
    vm_mib=$(( vm_mib < 4096 ? 4096 : vm_mib > 16384 ? 16384 : vm_mib ))
    want=$(( vm_mib * 256 + 24576 ))
    if (( udmabuf && maps < want )) && grep -qsx 0x10de /sys/class/drm/*/device/vendor 2>/dev/null; then
        raise=1048576
        while (( raise < want )); do raise=$(( raise * 2 )); done
        echo "note: vm.max_map_count is $maps; on NVIDIA GPUs, sudo sysctl -w vm.max_map_count=$raise avoids guest memory copies."
    fi

    local min_ttl_file=/sys/kernel/mm/lru_gen/min_ttl_ms min_ttl
    min_ttl=$(cat "$min_ttl_file" 2>/dev/null || echo 0)
    if [[ $min_ttl =~ ^[0-9]+$ ]] && (( min_ttl > 0 )); then
        echo "warning: $min_ttl_file is $min_ttl; set it to 0 to keep MGLRU from killing QEMU under load." >&2
    fi

    local usb_rule_file=/etc/udev/rules.d/70-reims-ctl-usb.rules
    local usb_rule_header='# reims-ctl: USB devices for VMs (reims-ctl usb --help)'
    local usb_rule='SUBSYSTEM=="usb", ENV{DEVTYPE}=="usb_device", ATTR{bDeviceClass}!="09", GROUP="kvm", MODE="0664", TAG+="uaccess"'
    local usb_hold_rule='SUBSYSTEM=="usb", ENV{DEVTYPE}=="usb_device", ENV{USBMUX_SUPPORTED}=="1", ATTR{serial}=="?*", TEST=="/run/user/*/reims-ctl/usb-hold/$attr{serial}", ENV{SYSTEMD_WANTS}="", ENV{USBMUX_SUPPORTED}=""'
    local foreign="" line
    if [[ -e $usb_rule_file ]]; then
        foreign=$(grep -vxF -e "$usb_rule_header" -e "$usb_rule" -e "$usb_hold_rule" "$usb_rule_file" 2>/dev/null || true)
    fi
    if [[ -e $usb_rule_file && -n $foreign ]]; then
        for line in "$usb_rule" "$usb_hold_rule"; do
            grep -qsxF "$line" "$usb_rule_file" 2>/dev/null ||
                echo "warning: $usb_rule_file holds lines LSM did not write, leaving it untouched; add this line yourself: $line" >&2
        done
    elif ! grep -qsxF "$usb_rule" "$usb_rule_file" 2>/dev/null || ! grep -qsxF "$usb_hold_rule" "$usb_rule_file" 2>/dev/null; then
        if printf '%s\n%s\n%s\n' "$usb_rule_header" "$usb_rule" "$usb_hold_rule" | run_root tee "$usb_rule_file" >/dev/null; then
            run_root udevadm control --reload && run_root udevadm trigger --subsystem-match=usb || true
        else
            echo "warning: could not install $usb_rule_file for USB passthrough." >&2
        fi
    fi
    return 0
}

# Verify we are not clobbering an existing non-LSM binary/wrapper (such as Reims's get.sh wrapper).
check_managed_bin_slot() {
    local dst=$1 target
    if [[ ! -e $dst && ! -L $dst ]]; then
        return 0
    fi
    if [[ -L $dst ]]; then
        target=$(readlink "$dst" 2>/dev/null || true)
        if [[ $target == "$HOME/.local/opt/reims-vgpu"* ]]; then
            return 0
        fi
    fi
    last="Refusing to overwrite existing $dst (not managed by LSM). Remove it or set REIMS_CTL to keep using it."
    echo "error: $last" >&2
    return 1
}

# Remove only LSM-managed prebuilt symlinks (pointing into ~/.local/opt/reims-vgpu*) so a
# subsequent source build in ~/.cargo/bin takes precedence without touching user wrappers.
remove_managed_prebuilt_links() {
    local b dst target
    for b in reims-ctl reims-restore reims-util; do
        dst="$HOME/.local/bin/$b"
        if [[ -L $dst ]]; then
            target=$(readlink "$dst" 2>/dev/null || true)
            if [[ $target == "$HOME/.local/opt/reims-vgpu"* ]]; then
                rm -f -- "$dst"
            fi
        fi
    done
    if [[ -L "$HOME/.local/opt/reims-vgpu" ]]; then
        target=$(readlink "$HOME/.local/opt/reims-vgpu" 2>/dev/null || true)
        if [[ $target == "$HOME/.local/opt/reims-vgpu-"* ]]; then
            rm -f -- "$HOME/.local/opt/reims-vgpu"
        fi
    fi
}

# Check declared glibc floor BEFORE installing runtime libraries or switching links.
check_staged_glibc() {
    local stage_dir=$1 needs has
    if [[ -f "$stage_dir/THIRD-PARTY.txt" ]]; then
        needs=$(sed -n 's/^- glibc \([0-9.]*\) or later.*/\1/p' "$stage_dir/THIRD-PARTY.txt" 2>/dev/null | head -n 1 || true)
        has=$(getconf GNU_LIBC_VERSION 2>/dev/null | sed -n 's/^glibc //p' || true)
        if [[ -n $needs && -n $has ]] && [[ "$(printf '%s\n' "$needs" "$has" | sort -V | sed -n 1p)" != "$needs" ]]; then
            echo "Prebuilt Reims needs glibc $needs (this system has $has); falling back to source build." >&2
            return 2
        fi
    fi
    if [[ ! -x "$stage_dir/bin/reims-ctl" ]]; then
        last="Prebuilt archive is missing bin/reims-ctl"
        echo "error: $last" >&2
        return 1
    fi
    return 0
}

# Run staged binaries AFTER runtime libraries are installed and BEFORE switching any symlink.
probe_staged_binaries() {
    local stage_dir=$1 err_out
    if ! err_out=$("$stage_dir/bin/reims-ctl" --version 2>&1); then
        echo "Staged reims-ctl cannot run on this system ($err_out); falling back to source build." >&2
        return 2
    fi
    if [[ -x "$stage_dir/qemu/bin/qemu-system-x86_64" ]]; then
        if ! err_out=$("$stage_dir/qemu/bin/qemu-system-x86_64" --version 2>&1); then
            echo "Staged qemu-system-x86_64 cannot run on this system ($err_out); falling back to source build." >&2
            return 2
        fi
    fi
    return 0
}

# Return codes:
#   0 = prebuilt installed and verified
#   2 = fall back to source build (e.g. older glibc, non-x86_64, or custom REIMS_REF/REIMS_REPO)
#   1 = hard failure (missing/bad checksum, unmanaged ~/.local/bin/reims-ctl, or failed mv/ln)
install_prebuilt_reims() {
    [[ ${LSM_BUILD_FROM_SOURCE:-} == 1 ]] && return 2
    [[ $(uname -m) == x86_64 ]] || return 2
    # Custom REIMS_REF or REIMS_REPO always builds that ref/repo from source.
    if [[ -n ${REIMS_REF:-} || -n ${REIMS_REPO:-} ]]; then
        return 2
    fi

    local want_tag="" pinned_sha=""
    if [[ -n ${REIMS_TAG:-} ]]; then
        want_tag=$REIMS_TAG
        if [[ $want_tag == "$pinned_prebuilt_tag" ]]; then
            pinned_sha=$pinned_prebuilt_sha256_x86_64
        fi
    elif (( upgrade )); then
        want_tag=latest
    elif (( prebuilt )); then
        want_tag=$pinned_prebuilt_tag
        pinned_sha=$pinned_prebuilt_sha256_x86_64
    elif [[ $ref == "$pinned_prebuilt_ref" ]]; then
        want_tag=$pinned_prebuilt_tag
        pinned_sha=$pinned_prebuilt_sha256_x86_64
    else
        # Default pinned commit uses the source build.
        return 2
    fi

    if ! command -v curl >/dev/null 2>&1; then
        install_pkg_list curl ca-certificates || return 2
    fi
    command -v curl >/dev/null 2>&1 || { last="curl is required to download prebuilt Reims"; return 1; }
    command -v tar >/dev/null 2>&1 || { last="tar is required to unpack prebuilt Reims"; return 1; }
    command -v sha256sum >/dev/null 2>&1 || { last="sha256sum is required to verify prebuilt Reims"; return 1; }

    local api_url release_json tag="" url="" sha_url="" asset_name="" expected_sha=""
    if [[ $want_tag == latest ]]; then
        api_url="${releases_api}/latest"
    else
        api_url="${releases_api}/tags/${want_tag}"
    fi

    step=1; last="Checking Reims prebuilt release (${want_tag})"; state running 1 "$last"
    release_json=$(curl -fsSL "$api_url" 2>/dev/null || true)
    if [[ -z $release_json ]]; then
        last="Could not fetch Reims release metadata from ${api_url}"
        echo "error: $last" >&2
        return 1
    fi

    if command -v jq >/dev/null 2>&1; then
        tag=$(printf '%s' "$release_json" | jq -r '.tag_name // empty')
        url=$(printf '%s' "$release_json" | jq -r '.assets[] | select(.name | endswith("linux-x86_64.tar.gz")) | .browser_download_url' | head -n 1)
        asset_name=$(printf '%s' "$release_json" | jq -r '.assets[] | select(.name | endswith("linux-x86_64.tar.gz")) | .name' | head -n 1)
        sha_url=$(printf '%s' "$release_json" | jq -r '.assets[] | select(.name == "SHA256SUMS") | .browser_download_url' | head -n 1)
        expected_sha=$(printf '%s' "$release_json" | jq -r '.assets[] | select(.name | endswith("linux-x86_64.tar.gz")) | (.digest // empty)' | head -n 1 | sed 's/^sha256://')
    else
        tag=$(printf '%s' "$release_json" | sed -n 's/.*"tag_name"[[:space:]]*:[[:space:]]*"\([^"]*\)".*/\1/p' | head -n 1)
        url=$(printf '%s' "$release_json" | grep -oE '(https?|file)://[^"]+linux-x86_64\.tar\.gz' | head -n 1 || true)
        sha_url=$(printf '%s' "$release_json" | grep -oE '(https?|file)://[^"]+/SHA256SUMS' | head -n 1 || true)
        asset_name=$(basename "$url")
    fi
    if [[ -z $url || -z $tag || -z $asset_name ]]; then
        last="Release ${want_tag} has no linux-x86_64.tar.gz asset"
        echo "error: $last" >&2
        return 1
    fi

    # Checksums: pinned release uses the repo-pinned SHA-256; opt-in --upgrade / REIMS_TAG
    # requires a verified SHA-256 from SHA256SUMS or release digest (never installs unchecked).
    if [[ -n $pinned_sha ]]; then
        expected_sha=$pinned_sha
    elif [[ -n $sha_url ]]; then
        local sha_line
        sha_line=$(curl -fsSL "$sha_url" 2>/dev/null | awk -v n="$asset_name" '$2 == n { print $1; exit }' || true)
        if [[ -n $sha_line ]]; then
            expected_sha=$sha_line
        fi
    fi
    if [[ ! $expected_sha =~ ^[0-9a-fA-F]{64}$ ]]; then
        last="Missing SHA-256 checksum for ${asset_name} (${tag}); refusing unchecked install"
        echo "error: $last" >&2
        return 1
    fi

    # Check bin slots before downloading/staging so we never clobber an unmanaged binary.
    local b
    for b in reims-ctl reims-restore reims-util; do
        check_managed_bin_slot "$HOME/.local/bin/$b" || return 1
    done

    local opt_dir="$HOME/.local/opt/reims-vgpu-${tag}-linux-x86_64"
    local cur_ctl cur_ver
    cur_ctl=$(reims_ctl || true)
    if [[ -n $cur_ctl && -L "$HOME/.local/bin/reims-ctl" && -d "$opt_dir/qemu/bin" ]]; then
        cur_ver=$("$cur_ctl" --version 2>/dev/null || true)
        if [[ $cur_ver == *"$tag"* ]]; then
            setup_prebuilt_host || return 1
            echo "Reims is already at ${tag}."
            return 0
        fi
    fi

    local tmp_tar cleanup_tar=1
    if [[ -n ${REIMS_PREBUILT_TARBALL:-} && -f ${REIMS_PREBUILT_TARBALL:-} ]]; then
        tmp_tar=$REIMS_PREBUILT_TARBALL
        cleanup_tar=0
        echo "Using cached Reims tarball: $tmp_tar"
    else
        step=2; last="Downloading prebuilt Reims ${tag} & QEMU"; state running 2 "$last"
        tmp_tar=$(mktemp /tmp/reims-vgpu.XXXXXX.tar.gz) || { last="Could not create temporary tarball file"; return 1; }
        if ! curl -fL --retry 3 "$url" -o "$tmp_tar"; then
            rm -f -- "$tmp_tar"
            last="Failed to download ${url}"
            return 1
        fi
    fi

    local actual_sha
    actual_sha=$(sha256sum "$tmp_tar" | awk '{print $1}')
    if [[ ${actual_sha,,} != "${expected_sha,,}" ]]; then
        (( cleanup_tar )) && rm -f -- "$tmp_tar"
        last="SHA-256 mismatch for ${asset_name}: expected ${expected_sha}, got ${actual_sha}"
        echo "error: $last" >&2
        return 1
    fi
    echo "Verified SHA-256 (${asset_name}): ${actual_sha}"

    local stage_dir="${opt_dir}.tmp.$$"
    rm -rf -- "$stage_dir"
    if ! mkdir -p "$stage_dir" "$HOME/.local/opt" "$HOME/.local/bin"; then
        (( cleanup_tar )) && rm -f -- "$tmp_tar"
        last="Could not create installation directories under $HOME/.local"
        return 1
    fi
    if ! tar -xzf "$tmp_tar" -C "$stage_dir" --strip-components=1; then
        rm -rf -- "$stage_dir"
        (( cleanup_tar )) && rm -f -- "$tmp_tar"
        last="Failed to extract ${asset_name}"
        return 1
    fi
    (( cleanup_tar )) && rm -f -- "$tmp_tar"

    # 1. Check glibc floor before installing runtime libraries.
    local check_rc=0
    check_staged_glibc "$stage_dir" || check_rc=$?
    if (( check_rc != 0 )); then
        rm -rf -- "$stage_dir"
        return "$check_rc"
    fi

    # 2. Install runtime libraries and run host checks before probing QEMU.
    local host_rc=0
    setup_prebuilt_host || host_rc=$?
    if (( host_rc != 0 )); then
        rm -rf -- "$stage_dir"
        return "$host_rc"
    fi

    # 3. Run the staged reims-ctl and QEMU before moving/linking anything.
    local probe_rc=0
    probe_staged_binaries "$stage_dir" || probe_rc=$?
    if (( probe_rc != 0 )); then
        rm -rf -- "$stage_dir"
        return "$probe_rc"
    fi

    if ! rm -rf -- "$opt_dir" || ! mv "$stage_dir" "$opt_dir"; then
        rm -rf -- "$stage_dir"
        last="Failed to move staged Reims into $opt_dir"
        return 1
    fi

    if ! ln -sfn "$opt_dir" "$HOME/.local/opt/reims-vgpu"; then
        last="Failed to update symlink $HOME/.local/opt/reims-vgpu"
        return 1
    fi
    for b in reims-ctl reims-restore reims-util; do
        if [[ -x "$opt_dir/bin/$b" ]]; then
            check_managed_bin_slot "$HOME/.local/bin/$b" || return 1
            if ! ln -sfn "$opt_dir/bin/$b" "$HOME/.local/bin/$b"; then
                last="Failed to link $HOME/.local/bin/$b"
                return 1
            fi
        fi
    done

    if ! "$HOME/.local/bin/reims-ctl" --version >/dev/null 2>&1; then
        last="Linked reims-ctl at $HOME/.local/bin/reims-ctl failed verification"
        return 1
    fi
    return 0
}

build_from_source() {
    local source_ref=$ref
    if (( prebuilt )) && [[ -z ${REIMS_REF:-} ]]; then
        source_ref=$pinned_prebuilt_ref
    elif (( upgrade )) && [[ -z ${REIMS_REF:-} ]]; then
        source_ref=master
    fi

    # Reims's installer needs git and curl before it can install the rest.
    step=1; last="Installing git and curl"; state running 1 "$last"
    if ! command -v git >/dev/null || ! command -v curl >/dev/null; then
        . /etc/os-release
        case " ${ID:-} ${ID_LIKE:-} " in
            *" debian "*|*" ubuntu "*) run_root apt-get update && run_root apt-get install -y git curl ca-certificates ;;
            *" fedora "*) run_root dnf install -y git-core curl ca-certificates ;;
            *" arch "*|*" cachyos "*) run_root pacman -S --needed --noconfirm git curl ca-certificates ;;
            *) fail "Install git and curl for ${ID:-this distro}, then try again." ;;
        esac
    fi

    step=2; last="Downloading Reims"; state running 2 "$last"
    if [[ ! -d $checkout/.git ]]; then
        rm -rf -- "$checkout"
        git init -q "$checkout"
        git -C "$checkout" remote add origin "$repo"
    else
        git -C "$checkout" remote set-url origin "$repo"
    fi
    git -C "$checkout" fetch --depth 1 origin "$source_ref"
    git -C "$checkout" checkout -q --detach FETCH_HEAD

    step=3; last="Building Reims and QEMU. This takes 20 to 60 minutes"; state running 3 "$last"
    setup_sudo_shim
    # --yes installs what it needs through sudo, which the shim above makes a window.
    "$checkout/scripts/install-ctl.sh" --yes
    remove_managed_prebuilt_links
}

prebuilt_rc=0
install_prebuilt_reims || prebuilt_rc=$?
if (( prebuilt_rc == 2 )); then
    build_from_source
elif (( prebuilt_rc != 0 )); then
    fail "${last:-Prebuilt Reims installation failed}"
fi

reims_ctl >/dev/null || fail "Reims's installer finished, but reims-ctl is not there."
state done 3 "Reims is installed"
echo "Done: $(reims_ctl)"
