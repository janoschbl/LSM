#!/usr/bin/env bash
# Offline harness for src/lsm/lsm-prepare.sh against a fake local GitHub release tree (file://).
set -euo pipefail

script=${1:?Usage: prepare_prebuilt.sh /path/to/lsm-prepare.sh}
tmp=$(mktemp -d)
trap 'chmod -R u+w "$tmp" 2>/dev/null || true; rm -rf -- "$tmp"' EXIT

make_tarball() { # out_tarball reims_ctl_body qemu_body [third_party_text]
    local out=$1 ctl_body=$2 qemu_body=$3 tp=${4:-}
    local stage=$tmp/pkg-build
    rm -rf -- "$stage"
    mkdir -p "$stage/reims-vgpu/bin" "$stage/reims-vgpu/qemu/bin"
    printf '#!/bin/sh\n%s\n' "$ctl_body" > "$stage/reims-vgpu/bin/reims-ctl"
    printf '#!/bin/sh\n%s\n' "$qemu_body" > "$stage/reims-vgpu/qemu/bin/qemu-system-x86_64"
    chmod +x "$stage/reims-vgpu/bin/reims-ctl" "$stage/reims-vgpu/qemu/bin/qemu-system-x86_64"
    if [[ -n $tp ]]; then
        printf '%s\n' "$tp" > "$stage/reims-vgpu/THIRD-PARTY.txt"
    fi
    tar -C "$stage" -czf "$out" reims-vgpu
}

write_release() { # api_file tag asset_url sha_url digest_field
    cat > "$1" <<EOF
{
  "tag_name": "$2",
  "assets": [
    {
      "name": "reims-vgpu-$2-linux-x86_64.tar.gz",
      "browser_download_url": "$3",
      "digest": "$5"
    }$( [[ -n $4 ]] && printf ',\n    {\n      "name": "SHA256SUMS",\n      "browser_download_url": "%s"\n    }' "$4" )
  ]
}
EOF
}

api=$tmp/api
mkdir -p "$api/tags" "$tmp/dl/glibc" "$tmp/dl/order" "$tmp/dl/tp"

# Build a working tarball and a broken (old-glibc simulation) tarball.
good_tar="$tmp/dl/reims-vgpu-2026-12-25.good001-linux-x86_64.tar.gz"
make_tarball "$good_tar" 'echo "reims-ctl 2026-12-25.good001"' 'echo "QEMU emulator version 9.2.0"'
good_sha=$(sha256sum "$good_tar" | awk '{print $1}')
printf '%s  reims-vgpu-2026-12-25.good001-linux-x86_64.tar.gz\n' "$good_sha" > "$tmp/dl/SHA256SUMS"

bad_glibc_tar="$tmp/dl/reims-vgpu-2026-12-25.glibc01-linux-x86_64.tar.gz"
make_tarball "$bad_glibc_tar" 'echo "reims-ctl 2026-12-25.glibc01"' 'echo "GLIBC_2.39 not found" >&2; exit 1'
bad_glibc_sha=$(sha256sum "$bad_glibc_tar" | awk '{print $1}')
printf '%s  reims-vgpu-2026-12-25.glibc01-linux-x86_64.tar.gz\n' "$bad_glibc_sha" > "$tmp/dl/glibc/SHA256SUMS"

# Fake local git repo for verifying source fallback / custom REIMS_REF / REIMS_REPO.
fake_repo=$tmp/fake-reims-repo
mkdir -p "$fake_repo/scripts"
cat > "$fake_repo/scripts/install-ctl.sh" <<'EOF'
#!/usr/bin/env bash
set -euo pipefail
mkdir -p "$HOME/.cargo/bin"
printf '#!/bin/sh\necho "reims-ctl source-built"\n' > "$HOME/.cargo/bin/reims-ctl"
chmod +x "$HOME/.cargo/bin/reims-ctl"
EOF
chmod +x "$fake_repo/scripts/install-ctl.sh"
git -C "$fake_repo" init -q -b master
git -C "$fake_repo" config user.email test@example.com
git -C "$fake_repo" config user.name test
git -C "$fake_repo" add scripts/install-ctl.sh
git -C "$fake_repo" commit -q -m "fake reims"
fake_commit=$(git -C "$fake_repo" rev-parse HEAD)

run_prep() { # home_dir [extra env + args...]
    local h=$1; shift
    env -u REIMS_CTL -u REIMS_REF -u REIMS_REPO -u REIMS_TAG -u REIMS_PREBUILT_TARBALL \
        HOME="$h" XDG_DATA_HOME="$h/.local/share" LSM_ROOT="$h/lsm" \
        LSM_SKIP_KERNEL_CHECK=1 LSM_SKIP_HOST_SETUP=1 LSM_ASKPASS=/bin/true \
        REIMS_RELEASES_API="file://$api" \
        "$@"
}

# 1. Missing checksum MUST stop the install with state=failed and non-zero exit.
write_release "$api/latest" "2026-12-25.good001" "file://$good_tar" "" ""
h1=$tmp/h1; mkdir -p "$h1"
if run_prep "$h1" bash "$script" --upgrade >/dev/null 2>&1; then
    echo "FAIL: missing checksum should have failed" >&2; exit 1
fi
grep -Fq 'state=failed' "$h1/lsm/prepare-status"
[[ ! -e "$h1/.local/bin/reims-ctl" ]]

# 2. Valid SHA256SUMS installs cleanly, switches links, and does NOT touch qemu/current.
write_release "$api/latest" "2026-12-25.good001" "file://$good_tar" "file://$tmp/dl/SHA256SUMS" ""
h2=$tmp/h2; mkdir -p "$h2"
run_prep "$h2" bash "$script" --upgrade >/dev/null
grep -Fq 'state=done' "$h2/lsm/prepare-status"
[[ -L "$h2/.local/bin/reims-ctl" ]]
[[ ! -e "$h2/.local/share/reims-ctl/qemu/current" && ! -L "$h2/.local/share/reims-ctl/qemu/current" ]]
"$h2/.local/bin/reims-ctl" --version | grep -Fq '2026-12-25.good001'

# 3. A link that can't be made MUST fail with state=failed (not state=done / exit 0).
# /proc takes no new files, not even from root, which CI runs as and which ignores chmod.
h3=$tmp/h3; mkdir -p "$h3/.local"
ln -s /proc "$h3/.local/bin"
if run_prep "$h3" bash "$script" --upgrade >"$tmp/h3.log" 2>&1; then
    echo "FAIL: an unwritable ~/.local/bin should have failed" >&2; exit 1
fi
grep -Fq 'state=failed' "$h3/lsm/prepare-status"
grep -Fq 'Failed to link' "$h3/lsm/prepare-status"

# 4. Existing unmanaged ~/.local/bin/reims-ctl (e.g., get.sh wrapper) MUST NOT be overwritten.
h4=$tmp/h4; mkdir -p "$h4/.local/bin"
printf '#!/bin/sh\necho "custom wrapper"\n' > "$h4/.local/bin/reims-ctl"
chmod +x "$h4/.local/bin/reims-ctl"
if run_prep "$h4" bash "$script" --upgrade >/dev/null 2>&1; then
    echo "FAIL: unmanaged ~/.local/bin/reims-ctl should not be overwritten" >&2; exit 1
fi
grep -Fq 'state=failed' "$h4/lsm/prepare-status"
grep -Fq 'custom wrapper' "$h4/.local/bin/reims-ctl"

# 5. Staged binary failure falls back to source build AND removes old managed prebuilt links
#    so the newly source-built ~/.cargo/bin/reims-ctl becomes active instead of the old prebuilt.
h5=$tmp/h5; mkdir -p "$h5"
write_release "$api/latest" "2026-12-25.good001" "file://$good_tar" "file://$tmp/dl/SHA256SUMS" ""
run_prep "$h5" bash "$script" --upgrade >/dev/null
[[ -L "$h5/.local/bin/reims-ctl" ]]
write_release "$api/latest" "2026-12-25.glibc01" "file://$bad_glibc_tar" "file://$tmp/dl/glibc/SHA256SUMS" ""
run_prep "$h5" \
    GIT_CONFIG_COUNT=1 \
    GIT_CONFIG_KEY_0="url.file://$fake_repo.insteadOf" \
    GIT_CONFIG_VALUE_0="https://github.com/steelbrain/reims-vgpu" \
    bash "$script" --upgrade >/dev/null
grep -Fq 'state=done' "$h5/lsm/prepare-status"
[[ ! -e "$h5/.local/bin/reims-ctl" && ! -L "$h5/.local/bin/reims-ctl" ]]
"$h5/.cargo/bin/reims-ctl" --version | grep -Fq 'source-built'

# 6. Custom REIMS_REF / REIMS_REPO skips prebuilt even when --upgrade is passed.
write_release "$api/latest" "2026-12-25.good001" "file://$good_tar" "file://$tmp/dl/SHA256SUMS" ""
h6=$tmp/h6; mkdir -p "$h6"
run_prep "$h6" REIMS_REPO="$fake_repo" REIMS_REF="$fake_commit" bash "$script" --upgrade >/dev/null
grep -Fq 'state=done' "$h6/lsm/prepare-status"
[[ ! -e "$h6/.local/bin/reims-ctl" ]]
"$h6/.cargo/bin/reims-ctl" --version | grep -Fq 'source-built'

# 7. Order of checks: glibc floor is checked first (before runtime lib install / QEMU probe),
#    runtime libs are installed BEFORE probing staged QEMU, and a failed package install fails
#    hard instead of silently falling back to a source build.
order_marker="$tmp/libs-installed"
order_bin="$tmp/order-bin"
mkdir -p "$order_bin"
cat > "$order_bin/dpkg-query" <<'EOF'
#!/bin/sh
exit 1
EOF
cat > "$order_bin/rpm" <<'EOF'
#!/bin/sh
exit 1
EOF
cat > "$order_bin/pacman" <<EOF
#!/bin/sh
if [ "\$1" = "-S" ]; then
    [ "\${FAKE_PKG_FAIL:-0}" = 1 ] && exit 1
    touch "$order_marker"
    exit 0
fi
exit 1
EOF
cat > "$order_bin/apt-cache" <<'EOF'
#!/bin/sh
printf '  Candidate: 1.0\n'
EOF
cat > "$order_bin/apt-get" <<EOF
#!/bin/sh
if [ "\$1" = "install" ]; then
    [ "\${FAKE_PKG_FAIL:-0}" = 1 ] && exit 1
    touch "$order_marker"
fi
exit 0
EOF
cat > "$order_bin/dnf" <<EOF
#!/bin/sh
[ "\${FAKE_PKG_FAIL:-0}" = 1 ] && exit 1
touch "$order_marker"
exit 0
EOF
cat > "$order_bin/sudo" <<'EOF'
#!/bin/sh
if [ "$1" = "-A" ]; then shift; fi
exec "$@"
EOF
chmod +x "$order_bin"/*

tp_marker="$tmp/tp-qemu-ran"
tp_tar="$tmp/dl/tp/reims-vgpu-2026-12-25.tp001-linux-x86_64.tar.gz"
make_tarball "$tp_tar" 'echo "reims-ctl 2026-12-25.tp001"' "touch \"$tp_marker\"; echo QEMU" '- glibc 99.0 or later'
tp_sha=$(sha256sum "$tp_tar" | awk '{print $1}')
printf '%s  reims-vgpu-2026-12-25.tp001-linux-x86_64.tar.gz\n' "$tp_sha" > "$tmp/dl/tp/SHA256SUMS"
write_release "$api/latest" "2026-12-25.tp001" "file://$tp_tar" "file://$tmp/dl/tp/SHA256SUMS" ""
h7=$tmp/h7; mkdir -p "$h7"
rm -f -- "$order_marker"
run_prep "$h7" \
    LSM_SKIP_HOST_SETUP=0 REIMS_INSTALL_SKIP_HOST_CHECKS=1 \
    PATH="$order_bin:$PATH" \
    GIT_CONFIG_COUNT=1 \
    GIT_CONFIG_KEY_0="url.file://$fake_repo.insteadOf" \
    GIT_CONFIG_VALUE_0="https://github.com/steelbrain/reims-vgpu" \
    bash "$script" --upgrade >/dev/null
[[ ! -e "$order_marker" ]]
[[ ! -e "$tp_marker" ]]
"$h7/.cargo/bin/reims-ctl" --version | grep -Fq 'source-built'

if [[ -r /etc/os-release ]] && grep -qiE '^(ID|ID_LIKE)=.*(debian|ubuntu|fedora|arch|cachyos)' /etc/os-release; then
    order_tar="$tmp/dl/order/reims-vgpu-2026-12-25.ord01-linux-x86_64.tar.gz"
    make_tarball "$order_tar" 'echo "reims-ctl 2026-12-25.ord01"' "test -f \"$order_marker\" || { echo missing lib >&2; exit 1; }; echo QEMU 9.2"
    order_sha=$(sha256sum "$order_tar" | awk '{print $1}')
    printf '%s  reims-vgpu-2026-12-25.ord01-linux-x86_64.tar.gz\n' "$order_sha" > "$tmp/dl/order/SHA256SUMS"
    write_release "$api/latest" "2026-12-25.ord01" "file://$order_tar" "file://$tmp/dl/order/SHA256SUMS" ""

    # Runtime library installation runs BEFORE staged QEMU is executed.
    h8=$tmp/h8; mkdir -p "$h8"
    rm -f -- "$order_marker"
    run_prep "$h8" \
        LSM_SKIP_HOST_SETUP=0 REIMS_INSTALL_SKIP_HOST_CHECKS=1 \
        PATH="$order_bin:$PATH" \
        bash "$script" --upgrade >/dev/null
    grep -Fq 'state=done' "$h8/lsm/prepare-status"
    [[ -f "$order_marker" ]]
    "$h8/.local/bin/reims-ctl" --version | grep -Fq '2026-12-25.ord01'

    # A failed runtime library install MUST fail hard (not fall back to a source build).
    h9=$tmp/h9; mkdir -p "$h9"
    rm -f -- "$order_marker"
    if run_prep "$h9" \
        LSM_SKIP_HOST_SETUP=0 REIMS_INSTALL_SKIP_HOST_CHECKS=1 FAKE_PKG_FAIL=1 \
        PATH="$order_bin:$PATH" \
        GIT_CONFIG_COUNT=1 \
        GIT_CONFIG_KEY_0="url.file://$fake_repo.insteadOf" \
        GIT_CONFIG_VALUE_0="https://github.com/steelbrain/reims-vgpu" \
        bash "$script" --upgrade >/dev/null 2>&1; then
        echo "FAIL: failed runtime library install should have failed" >&2; exit 1
    fi
    grep -Fq 'state=failed' "$h9/lsm/prepare-status"
    [[ ! -e "$h9/.cargo/bin/reims-ctl" ]]
fi

echo "prepare_prebuilt: all 7 checks passed"
