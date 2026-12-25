# Use LSM

The easiest way is the LSM app: open **LSM** from your app menu, or run `lsm-launcher`. It lists your Mac apps, opens them, installs new ones and adds them to your desktop. See [The LSM app](launcher.md). Everything below works from a terminal too.

## Start the window session

```sh
lsm run com.apple.Safari
```

This starts the VM, opens Safari, and shows every Mac window as a Linux window. Leave the terminal open. Press `Ctrl+C` to quit the viewer. The runtime keeps running.

## Commands

Run these from a second terminal.

| Command | What it does |
| --- | --- |
| `lsm doctor` | Checks the host and the runtime. |
| `lsm prepare [--prebuilt\|--upgrade]` | Installs LSM's pinned Reims version, or opts in to the pinned prebuilt release (`--prebuilt`) or newest upstream release (`--upgrade`). |
| `lsm setup --accept-license` | Downloads and installs macOS. See [Set up macOS](setup.md). |
| `lsm setup --accept-license --vm-dir <dir>` | The same, with macOS in `<dir>`. Only before macOS exists. |
| `lsm setup --repair` | Redoes only the account, SSH and auto-login step. |
| `lsm run [--idle-pause-secs N] [app ...]` | Starts the runtime and shows its app windows. Optional `--idle-pause-secs N` overrides the `idle-pause` setting for this session. |
| `lsm open <app>` | Opens a Mac app by bundle ID (`com.apple.Safari`), name, or path. |
| `lsm install <file>` | Installs a `.dmg`, `.pkg`, `.zip` or `.app` into the runtime. |
| `lsm apps [--refresh]` | Lists the Mac apps. `--refresh` asks the running macOS and copies their icons. |
| `lsm app <bundle> [what value]` | Shows or changes how an app sits on your desktop: `menu`, `pin`, `desktop` and `login` take `on` or `off`, and `shortcut` takes keys like `"SUPER + ALT + X"` or `off`. See [The LSM app](launcher.md#from-the-command-line). |
| `lsm integration` | Shows what this distro and desktop support. |
| `lsm desktop <bundle> [name]` | Adds an app menu entry for a Mac app. `--remove` takes it away. |
| `lsm shell [command]` | Opens a shell, or runs one command, inside the runtime. |
| `lsm mount [dir]` | Mounts the macOS home folder on Linux (default `~/MacHome`). See [Mount macOS files](#mount-macos-files). |
| `lsm unmount [dir]` | Unmounts the macOS home folder (default `~/MacHome`). |
| `lsm screenshot <file.png>` | Saves the runtime's screen as a PNG, or as a PPM with a `.ppm` name. See [Drive macOS from a script](#drive-macos-from-a-script). |
| `lsm move`, `click`, `drag`, `scroll`, `key`, `type` | Send pointer and keyboard input to the runtime. |
| `lsm status` | Prints the window session as JSON. |
| `lsm pause` | Closes the window session and pauses macOS in memory. `lsm open` and `lsm run` resume it. Jobs inside macOS stop running while paused. |
| `lsm wake` | Resumes an idle-paused macOS VM without restarting the window session. |
| `lsm stop` | Shuts the runtime down. |

## Install an app

```sh
lsm install ~/Downloads/App.dmg
lsm open App
lsm app com.example.App menu on
```

`lsm install` prints one `APP <bundle id>  <name>  <version>  <path>  <icon>` line per installed app on stdout, copies the app's icon to `~/.local/share/lsm/icons/`, updates the app list, and shows the matching `lsm app` command. Run that command to get an app menu entry with the real icon. The LSM app does this for you.

The app has to support x86-64. If a launch fails, try the bundle ID instead of the name.

## Drive macOS from a script

These commands go through QEMU, not through macOS, so they also work without a window session, at the login screen and on system dialogs. The runtime has to be running; if it is paused, the command wakes it first.

```sh
lsm screenshot shot.png
lsm click 640 400
lsm click 640 400 --double
lsm click 640 400 --button right
lsm drag 100 100 500 300
lsm scroll 640 400 -9
lsm key meta_l v
lsm type 'Hello, world'
```

- Positions are pixels of the screenshot, from the top left. When `--screen` is omitted, LSM queries the live framebuffer size from the running runtime. Pass `--screen 2560x1440` as a fast override when you already know the screenshot size.
- `scroll` takes lines, up is positive. One wheel step is three lines, and one command scrolls at most 300.
- `key` takes [QEMU key names](https://www.qemu.org/docs/master/interop/qemu-qmp-ref.html) and presses them together. `meta_l` is Command, `alt` is Option, `ret` is Return.
- `type` knows the characters of a US keyboard and expects macOS to use that layout. Put `--` before text that starts with `--`. Don't type passwords this way: other programs on your computer can read the command line.
- `--json` prints the result as JSON. The exit code is 0 on success, 1 when the runtime didn't take the command, and 2 for a wrong argument.
- Run one command at a time. QEMU answers one client per socket, so a second command can fail while a long `type` runs.

## Mount macOS files

```sh
lsm mount           # mounts /Users/wsm at ~/MacHome
lsm unmount         # unmounts ~/MacHome
```

- **Host requirements**: `sshfs` (and `fusermount3`) must be installed on Linux. `python3` is also needed on the host for the `AF_VSOCK` fast path.
- **Transport**: When `/dev/vsock` and a guest vsock CID are available, `lsm mount` uses `lsm-vsock-sftp` to authenticate a one-time token over SSH and hand off SFTP directly to `AF_VSOCK`.
- **Guest `python3` requirement**: The `AF_VSOCK` listener runs via `python3` inside macOS (Homebrew Python or `/usr/bin/python3` when Xcode Command Line Tools are installed, e.g. via `lsm capture-setup`). On a clean macOS guest without Command Line Tools or Homebrew Python, `lsm-vsock-sftp` skips `/usr/bin/python3` (so macOS does not pop up the Command Line Tools installer dialog) and falls back transparently to `sshfs` over SSH/TCP.
- Set `LSM_MOUNT_TRANSPORT=tcp` to force the plain SSH/TCP path.

## Troubleshooting

- Run `lsm doctor` first. It tells you what is missing.
- If setup stops, read the end of `~/.local/share/lsm/setup.log` (from the app) or the terminal. The error names reims-ctl's reason when reims-ctl failed. Then run setup again.
- If macOS is installed but SSH or sign-in fails, run `lsm setup --repair`.
- If `lsm run` prints that it lost the connection, wait. It retries on its own.
- If `lsm prepare` (the Reims install) fails, the app shows why and **Try again** continues. The output is in `~/.local/share/lsm/prepare.log`.
- `reims-ctl doctor` shows the GPU and QEMU state.
- `lsm status` prints the window session as JSON. Pipe it into `jq` to read it.
