# Configuration

## Settings

`lsm config` lists the settings, `lsm config <key> <value>` changes one. They're stored in `~/.config/lsm/config` and take effect at the next `lsm run`.

| Setting | Values | Effect |
| --- | --- | --- |
| `window-mode` | `floating` (default), `tiled` | `tiled` is experimental. Hyprland tiles macOS windows like any other app. See [Tiling](hyprland.md#tile-app-windows-experimental). |
| `capture-mode` | `desktop-crop` (default), `independent` | Stream each Mac window separately and match its size to Linux. See [Independent capture](hyprland.md#independent-window-capture). |
| `inline-modals` | `on` (default), `off` | Experimental. In independent capture, attached dialogs such as Save stay inside their app's window. `off` restores separate dialog windows. |
| `background-clipboard` | `off` (default), `on` | `off` syncs copied text while an LSM window has the focus. `on` also syncs in the background and adds PNG images. It hands everything you copy on Linux to macOS, except entries your password manager marks as secret, which still wait for the focus. Needs Wayland and `wl-clipboard`. |
| `idle-pause` | `0` (default), `60`, `120`, `180`, `300` | Seconds with zero visible Mac windows before `lsm run` pauses the VM in memory to save CPU (`0` disables). Resumes automatically on `lsm open`, `lsm wake`, `lsm shell`, `lsm install`, `lsm apps --refresh`, and direct input/screenshot commands, and stays suppressed while `lsm shell`, `lsm install`, `lsm apps --refresh`, or an `sshfs` mount to the guest is active. |
| `start-at-login` | `no` (default), `yes` | Starts macOS when you log in, so Mac apps open in seconds. Writes `~/.config/autostart/lsm.desktop`, or an `exec-once` hook on Hyprland without uwsm. |

The LSM app and `lsm app` also keep these in the same file. Change them through the app or `lsm app`, which also update the files that depend on them:

| Key | Holds |
| --- | --- |
| `login-apps` | The bundle IDs that open when you log in. |
| `shortcut.<bundle id>` | That app's Hyprland shortcut, like `SUPER + ALT + X`. |
| `menu-new-apps` | `no` keeps apps you install in the LSM app out of the app menu. |
| `vm-dir` | Where setup puts macOS, set by the setup guide or `lsm setup --vm-dir`. Once macOS exists, LSM finds it through reims-ctl's list of VMs instead. |

Each setting can be overridden by a variable, such as `LSM_WINDOW_MODE=tiled`.

## Variables

Set these variables in the terminal where you run `lsm run`.

| Variable | Effect |
| --- | --- |
| `LSM_MONITOR=HDMI-A-1` | Fits the VM's screen to this Hyprland monitor instead of the largest one. |
| `LSM_RESOLUTION=1920x1080` | Sets the VM's resolution directly. |
| `LSM_KEEP_RESOLUTION=1` | Keeps a running VM at its current resolution. By default, LSM may restart the VM when the resolution has to change. |
| `LSM_KEYBOARD=de` | Sets the macOS keyboard layout. Otherwise LSM reads `XKBLAYOUT` from `/etc/vconsole.conf`. |
| `LSM_GUEST_EVENTS=0` | Independent capture: sends all input through QEMU instead of letting LSMCapture post it in macOS. |
| `LSM_RENDERER=software` | Draws windows on the CPU, through Wayland shared memory where possible. This is the default on hosts without a GPU. An SDL renderer name, such as `opengl` or `vulkan`, forces that one. |
| `LSM_TILE_DEBUG=1` | Logs every window drag that tiling makes in macOS. |
| `LSM_SKIP_SPACE_CHECK=1` | Lets setup start when the free-space check fails. |
| `LSM_IDLE_PAUSE_SECS=60` | Overrides the `idle-pause` setting for `lsm run` (seconds with no visible windows before auto-pausing; `0` disables). |
| `LSM_MOUNT_TRANSPORT=tcp` | Forces `lsm mount` to use plain SSH/TCP instead of the `AF_VSOCK` direct SFTP transport. |
| `LSM_ROOT=/path` | Stores LSM's runtime state here instead of under `$XDG_DATA_HOME/lsm`, which is usually `~/.local/share/lsm`. |

LSMCapture reads `LSM_CAPTURE_FPS` (`1` to `120`) inside macOS, so setting it on Linux has no effect. It replaces the adaptive frame rate of independent capture with a fixed one, also while idle. Run `launchctl setenv LSM_CAPTURE_FPS 60` in Terminal in macOS, then quit LSMCapture. LSM starts it again when it reconnects.

## Coming from the WSM Linux port

Legacy `WSM_*` variables still work when the matching `LSM_*` variable is unset. LSM also recognizes the older `wsm-default` VM and its guest account.
