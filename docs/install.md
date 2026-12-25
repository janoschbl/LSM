# Install

LSM runs macOS in a VM and shows each Mac app as its own Linux window. Installing takes three
steps. You don't need a terminal.

```{warning}
LSM is an **alpha**. It is tested on **Omarchy 4** with Hyprland. The installer also works on
Ubuntu, Debian and Fedora, but nobody has booted macOS there yet. See [Status](status.md).
```

## 1. Download the installer

Open the [latest release](https://github.com/janoschbl/LSM/releases) and download
**`LSM-Installer-<version>-x86_64.run`**.

## 2. Run it

Right-click the file, open **Properties**, and turn on **Allow executing as program** (in KDE:
**Permissions**). Then double-click it. If your file manager asks, choose **Run**.

Or in a terminal:

```sh
sh ~/Downloads/LSM-Installer-*-x86_64.run
```

The installer puts LSM in your home folder, adds **LSM** to your app menu, and opens it. If
your distro is missing a library the app needs, a window asks for your password once.

## 3. Follow the LSM app

The app checks your PC and shows what is left. Each red item has a button:

| Item | What the button does |
| --- | --- |
| **Virtualization (KVM)** | **Fix it** adds you to the `kvm` group. Log out and back in afterwards. If `/dev/kvm` is missing, turn on VT-x or AMD-V in your firmware settings. |
| **Linux kernel** | macOS needs **Linux 7.2 or newer**. Update the kernel with your distro's updater and restart. |
| **Reims (runs macOS)** | **Install** builds Reims, the GPU layer and QEMU that LSM drives. It takes 20 to 60 minutes, asks for your password in a window, and keeps going if you close the app. |

Then the app downloads macOS from Apple and sets it up. That takes one to two hours and about
80 GB of disk. See [Set up macOS](setup.md).

## What you need

- An x86-64 PC with Linux **7.2 or newer**, and a working Vulkan driver.
- Access to `/dev/kvm` and `/dev/udmabuf`. The Reims install sets up `/dev/udmabuf` and offers to join the `kvm` group.
- About 80 GB of free disk space. 16 GB of RAM is recommended.
- Intel builds of the Mac apps you want to run.

## Other ways to install

Every release publishes the same program in several forms. They all open the same LSM app; you
install Reims from it afterwards.

| File | Use it on | Install |
| --- | --- | --- |
| `LSM-Installer-<version>-x86_64.run` | Any x86-64 distro with glibc 2.34+ | The steps above |
| `lsm_<version>_amd64.deb` | Ubuntu 22.04+, Debian 12+ | `sudo apt install ./lsm_<version>_amd64.deb` |
| `lsm-<version>.x86_64.rpm` | Fedora 43+ | `sudo dnf install ./lsm-<version>.x86_64.rpm` |
| `LSM-<version>-x86_64.AppImage` | Any x86-64 distro with glibc 2.34+ and GTK 4.6+ | `chmod +x` it. Without arguments it opens the LSM app; with arguments it's `lsm`. Copy it to `~/.local/bin/lsm` so `lsm` works as a command. |
| `LSM-linux-x86_64.tar.gz` | Anywhere, without root for LSM itself | Extract, run `bash runtime-deps.sh --install`, use `bin/lsm` |

```{note}
CI installs the `.deb` and `.rpm` in Ubuntu 22.04, 24.04 and 26.04, Debian 12 and 13, and
Fedora 43 and 45 containers, runs the installer, `lsm doctor` and an uninstall. It does not
start a VM, use KVM, or touch a GPU.
```

Check what you downloaded:

```sh
sha256sum -c --ignore-missing SHA256SUMS
gh attestation verify LSM-Installer-<version>-x86_64.run -R janoschbl/LSM   # built by this repo's workflow
```

The AppImage needs FUSE; without it, run it with `--appimage-extract-and-run`.

## Install Reims yourself

The LSM app and `lsm prepare` do this for you. By hand, from a terminal:

```sh
git clone https://github.com/steelbrain/reims-vgpu
reims-vgpu/scripts/install-ctl.sh
```

`lsm prepare` installs the Reims commit LSM was tested against (`eadc8b4`) from source by default.

Optional modes:

- `lsm prepare --prebuilt`: installs the repo-pinned prebuilt Reims release (`2026-12-22.6f5b0c8`, verified against its pinned SHA-256), checks the host glibc floor, installs Linux runtime libraries and host setup, and probes the staged `reims-ctl` and `qemu-system-x86_64` binaries before switching links (falling back to a source build on older glibc hosts such as Ubuntu 22.04, Ubuntu 24.04, or Debian 12).
- `lsm prepare --upgrade`: opts in to the newest upstream prebuilt release (verified against the release's `SHA256SUMS`; stops if no checksum is available).
- `REIMS_REF=master` or `REIMS_REPO=<url>`: skips the prebuilt path and builds that commit or fork from source.
- An existing unmanaged `~/.local/bin/reims-ctl` (such as a wrapper created by Reims's `get.sh`) is never overwritten silently.

## Remove LSM

- Installer: `sh LSM-Installer-<version>-x86_64.run --uninstall`.
- `.deb` or `.rpm`: `sudo apt remove lsm` or `sudo dnf remove lsm`.
- AppImage or archive: delete the file or the extracted directory.

Your macOS VM and settings in `~/.local/share/lsm` and `~/.local/share/reims-ctl` stay until you
delete them.

## Arch Linux and Omarchy

On Omarchy, install the build tools first, then use the installer above, or build the package
from Git against Arch's own SDL3 and GTK 4:

```sh
sudo pacman -S --needed sdl3 gtk4 lz4 wayland pkgconf cmake ninja gcc openssh
git clone https://github.com/janoschbl/LSM.git
cd LSM/packaging/arch
makepkg -si
```

It builds `main`. Set `LSM_BRANCH=dev` to build another branch, or `LSM_GIT=file:///path/to/clone`
to build a local clone. `sudo pacman -R lsm-git` removes it.

## Build from source

```sh
git clone https://github.com/janoschbl/LSM.git
cd LSM
cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=RelWithDebInfo
cmake --build build
cmake --install build --prefix "$HOME/.local"
```

Add `~/.local/bin` to your `PATH` if it is not there already. The LSM app is built when GTK 4.6
or newer is installed (`libgtk-4-dev` on Debian and Ubuntu, `gtk4-devel` on Fedora, `gtk4` on Arch).
`-DLSM_LAUNCHER=OFF` skips it.

To run the tests, which need no VM, use `ctest --test-dir build --output-on-failure`. The package builds run them too.

## Check the host

```sh
lsm doctor
```

`lsm doctor` checks KVM, the guest scripts and SSH access to the runtime. The GPU and QEMU checks live in `reims-ctl doctor`.

Next: [set up macOS](setup.md).
