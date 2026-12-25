# Roadmap

This is what I want to build. Nothing here has a date, and the order can change. LSM is alpha software, so everything below is subject to change.

## Done, in alpha

These exist, but are not verified on real hardware outside Omarchy.

- **Release packages.** Every push to `main` builds a `.deb`, an `.rpm`, an AppImage and a `.tar.gz` and publishes them as a [GitHub prerelease](https://github.com/janoschbl/LSM/releases). See [Releases](releases.md).
- **Setup guide in the LSM app.** The first setup needs no terminal. The guide checks the PC, takes the folder and Apple's license, and shows the download and each step. See [Set up macOS](setup.md#from-the-lsm-app). Tested against a stand-in for reims-ctl; a full run on a fresh PC is still to do. The Reims install button (`lsm prepare`) is untested against the real build.
- **Automated install checks** in Ubuntu 22.04, 24.04 and 26.04, Debian 12 and 13, and Fedora 43 and 45 containers, on GitHub Actions.

## Next

- **Tiling by default.** Today Mac windows need a float rule in Hyprland, so they sit on top of your layout. I want them to join the tiling layout like any other window, with floating as the exception for dialogs and popups.
- **Ubuntu and Debian on real hardware.** Boot macOS with the `.deb` on a stock install and fix what breaks.
- **Fedora on real hardware.** Same thing with the `.rpm`.
- **Prebuilt Reims.** The installer builds Reims on the user's PC (`lsm prepare`, 20 to 60 minutes). A prebuilt Reims would cut that to minutes. Reims is GPL/LGPL, so shipping it is allowed.
- **An apt and dnf repository**, so updates come through the package manager.
- **Other Hyprland and tiling setups.** Omarchy is the only tested host right now.

## Soon

- **A custom app launcher and installer.** Browse and install Mac apps without the terminal, instead of `lsm install ~/Downloads/App.dmg`.
- **Smoother animation.** Window animation and video should keep up with the host.
- **Lower input latency.** Keyboard and mouse should feel local.
- **Cleaner rendering** when Mac windows overlap.
- **Shared folders** between Linux and macOS.
- **Real window titles.** Window titles should follow what macOS shows, so your window switcher and bar are useful.

## Ideas

These are things that would be cool. I haven't committed to any of them.

- Open a `.dmg`, `.pkg` or `.app` from your file manager with LSM.
- Mac notifications as Linux notifications.
- Drag and drop files between Linux and macOS windows.
- HiDPI and fractional scaling that follows the host.
- Multi-monitor support.
- Mac menu bar mirrored into each app window.
- Suspend and resume the VM so apps open fast.
- A lighter runtime mode that uses less RAM and disk.
- The iOS Simulator, and USB passthrough for debugging on a real iPhone from Xcode.
- Packages for the AUR and Flatpak.

If you want something on this list sooner, [open an issue](https://github.com/janoschbl/LSM/issues).
