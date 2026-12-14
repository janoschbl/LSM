#!/usr/bin/env bash
# Gets this PC ready to run macOS: installs or upgrades Reims (reims-ctl and its QEMU), with the
# admin password asked in a window instead of a terminal. Run by `lsm prepare` and by the LSM app.
# Safe to run again: it picks up where it stopped, and does nothing once Reims is installed unless
# `--upgrade` (or `--force`) is passed.
#
# Writes $LSM_ROOT/prepare-status (state=running|done|failed, step, text) for the LSM app and
# its output to the terminal, or to $LSM_ROOT/prepare.log when the app started it.
set -euo pipefail

root=${LSM_ROOT:-${XDG_DATA_HOME:-$HOME/.local/share}/lsm}
status=$root/prepare-status
checkout=$root/reims-vgpu
# The Reims commit LSM was tested against for source fallback. REIMS_REF=master takes the newest instead.
ref=${REIMS_REF:-eadc8b4a0d8b790918fba59dc487578bb18943f3}
repo=${REIMS_REPO:-https://github.com/steelbrain/reims-vgpu}
mkdir -p "$root"

upgrade=0
for arg in "$@"; do
    case "$arg" in
        --check)
            if [[ -n ${REIMS_CTL:-} && -x $REIMS_CTL ]]; then exit 0; fi
            for c in "$HOME/.local/bin/reims-ctl" "$HOME/.cargo/bin/reims-ctl"; do
                [[ -x $c ]] && exit 0
            done
            command -v reims-ctl >/dev/null 2>&1
            exit $?
            ;;
        --upgrade|--force)
            upgrade=1
            ;;
        -h|--help)
            echo "Usage: lsm-prepare.sh [--check | --upgrade]"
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
trap 'rc=$?; [[ $rc == 0 ]] || state failed "$step" "${last:-Stopped}"' EXIT

reims_ctl() {
    if [[ -n ${REIMS_CTL:-} && -x $REIMS_CTL ]]; then printf '%s\n' "$REIMS_CTL"; return 0; fi
    for c in "$HOME/.local/bin/reims-ctl" "$HOME/.cargo/bin/reims-ctl"; do
        [[ -x $c ]] && { printf '%s\n' "$c"; return 0; }
    done
    local c
    c=$(command -v reims-ctl 2>/dev/null || true)
    [[ -n $c ]] && printf '%s\n' "$c"
}

setup_sudo_shim() {
    [[ -n ${shim:-} ]] && return 0
    shim=$(mktemp -d)
    trap 'rc=$?; rm -rf -- "$shim"; [[ $rc == 0 ]] || state failed "$step" "${last:-Stopped}"' EXIT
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

if (( ! upgrade )) && reims_ctl >/dev/null; then
    state done 3 "Reims is installed"
    echo "Reims is already installed: $(reims_ctl) ($("$(reims_ctl)" --version 2>/dev/null || true))"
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

# Reims's installer needs git and curl before it can install the rest.
step=1; last="Installing git and curl"; state running 1 "$last"
if ! command -v git >/dev/null || ! command -v curl >/dev/null; then
    setup_sudo_shim
    . /etc/os-release
    case " ${ID:-} ${ID_LIKE:-} " in
        *" debian "*|*" ubuntu "*) sudo apt-get update && sudo apt-get install -y git curl ca-certificates ;;
        *" fedora "*) sudo dnf install -y git-core curl ca-certificates ;;
        *" arch "*) sudo pacman -S --needed --noconfirm git curl ca-certificates ;;
        *) fail "Install git and curl for ${ID:-this distro}, then try again." ;;
    esac
fi

install_prebuilt_reims() {
    [[ $(uname -m) == x86_64 ]] || return 1
    [[ ${REIMS_FROM_SOURCE:-0} == 0 ]] || return 1
    step=2; last="Checking latest prebuilt Reims & QEMU release"; state running 2 "$last"

    local api_url="https://api.github.com/repos/steelbrain/reims-vgpu/releases/latest"
    if [[ -n ${REIMS_TAG:-} ]]; then
        api_url="https://api.github.com/repos/steelbrain/reims-vgpu/releases/tags/${REIMS_TAG}"
    fi

    local release_json tag url sha_url asset_name expected_sha=""
    release_json=$(curl -fsSL "$api_url" 2>/dev/null || true)
    [[ -n "$release_json" ]] || return 1

    if command -v jq >/dev/null 2>&1; then
        tag=$(printf '%s' "$release_json" | jq -r '.tag_name // empty')
        url=$(printf '%s' "$release_json" | jq -r '.assets[] | select(.name | endswith("linux-x86_64.tar.gz")) | .browser_download_url' | head -n 1)
        asset_name=$(printf '%s' "$release_json" | jq -r '.assets[] | select(.name | endswith("linux-x86_64.tar.gz")) | .name' | head -n 1)
        sha_url=$(printf '%s' "$release_json" | jq -r '.assets[] | select(.name == "SHA256SUMS") | .browser_download_url' | head -n 1)
        expected_sha=$(printf '%s' "$release_json" | jq -r '.assets[] | select(.name | endswith("linux-x86_64.tar.gz")) | (.digest // empty)' | head -n 1 | sed 's/^sha256://')
    else
        url=$(printf '%s' "$release_json" | grep -oE 'https://github\.com/steelbrain/reims-vgpu/releases/download/[^"]+linux-x86_64\.tar\.gz' | head -n 1 || true)
        sha_url=$(printf '%s' "$release_json" | grep -oE 'https://github\.com/steelbrain/reims-vgpu/releases/download/[^"]+/SHA256SUMS' | head -n 1 || true)
        asset_name=$(basename "$url")
        tag=$(printf '%s' "$url" | sed -E 's#.*/download/([^/]+)/.*#\1#')
    fi
    [[ -n "$url" && -n "$tag" ]] || return 1

    # Skip download if already on this exact release tag.
    local cur_ctl cur_ver opt_dir
    opt_dir="$HOME/.local/opt/reims-vgpu-${tag}-linux-x86_64"
    cur_ctl=$(reims_ctl || true)
    if [[ -n "$cur_ctl" && -d "$opt_dir/qemu/bin" ]]; then
        cur_ver=$("$cur_ctl" --version 2>/dev/null || true)
        if [[ "$cur_ver" == *"$tag"* ]]; then
            echo "Reims is already at ${tag}."
            return 0
        fi
    fi

    # Fetch authoritative SHA256SUMS if published.
    if [[ -n "$sha_url" ]]; then
        local sha_line
        sha_line=$(curl -fsSL "$sha_url" 2>/dev/null | grep -F "  ${asset_name}" | head -n 1 || true)
        if [[ -n "$sha_line" ]]; then
            expected_sha="${sha_line%% *}"
        fi
    fi

    local tmp_tar cleanup_tar=1
    if [[ -n ${REIMS_PREBUILT_TARBALL:-} && -f ${REIMS_PREBUILT_TARBALL:-} ]]; then
        tmp_tar="$REIMS_PREBUILT_TARBALL"
        cleanup_tar=0
        echo "Using cached Reims tarball: $tmp_tar"
    else
        step=2; last="Downloading prebuilt Reims ${tag} & QEMU"; state running 2 "$last"
        tmp_tar=$(mktemp /tmp/reims-vgpu.XXXXXX.tar.gz)
        curl -fL --retry 3 "$url" -o "$tmp_tar" || { rm -f "$tmp_tar"; return 1; }
    fi

    if [[ -n "$expected_sha" ]]; then
        local actual_sha
        actual_sha=$(sha256sum "$tmp_tar" | awk '{print $1}')
        if [[ "$actual_sha" != "$expected_sha" ]]; then
            (( cleanup_tar )) && rm -f "$tmp_tar"
            fail "SHA256 mismatch for ${asset_name}: expected ${expected_sha}, got ${actual_sha}"
        fi
        echo "Verified SHA256 (${asset_name}): ${actual_sha}"
    fi

    # Stage into a fresh versioned directory so any currently running older QEMU stays undisturbed.
    local stage_dir="${opt_dir}.tmp.$$"
    rm -rf "$stage_dir"
    mkdir -p "$stage_dir" "$HOME/.local/opt" "$HOME/.local/bin" "$HOME/.local/share/reims-ctl/qemu"
    if ! tar -xzf "$tmp_tar" -C "$stage_dir" --strip-components=1; then
        rm -rf "$stage_dir"
        (( cleanup_tar )) && rm -f "$tmp_tar"
        return 1
    fi
    (( cleanup_tar )) && rm -f "$tmp_tar"

    rm -rf "$opt_dir"
    mv "$stage_dir" "$opt_dir"

    # Atomically repoint active symlinks to the newly staged versioned install.
    ln -sfn "$opt_dir" "$HOME/.local/opt/reims-vgpu"
    for b in reims-ctl reims-restore reims-util; do
        [[ -x "$opt_dir/bin/$b" ]] && ln -sfn "$opt_dir/bin/$b" "$HOME/.local/bin/$b"
    done
    if [[ -d "$opt_dir/qemu" ]]; then
        ln -sfn "$opt_dir/qemu" "$HOME/.local/share/reims-ctl/qemu/current"
    fi

    reims_ctl >/dev/null
}

if ! install_prebuilt_reims; then
    setup_sudo_shim
    step=2; last="Downloading Reims source"; state running 2 "$last"
    if [[ ! -d $checkout/.git ]]; then
        rm -rf -- "$checkout"
        git init -q "$checkout"
        git -C "$checkout" remote add origin "$repo"
    fi
    git -C "$checkout" fetch --depth 1 origin "$ref"
    git -C "$checkout" checkout -q --detach FETCH_HEAD

    step=3; last="Building Reims and QEMU from source (20 to 60 minutes)"; state running 3 "$last"
    # --yes installs what it needs through sudo, which the shim above makes a window.
    "$checkout/scripts/install-ctl.sh" --yes
fi

reims_ctl >/dev/null || fail "Reims's installer finished, but reims-ctl is not there."
state done 3 "Reims is installed"
echo "Done: $(reims_ctl) ($("$(reims_ctl)" --version 2>/dev/null || true))"
