# How it works

The Linux host lives in `src/lsm/`. The scripts that run inside the macOS guest live in `src/lsm-guest/`.

1. **VM.** LSM uses [reims-ctl](https://github.com/steelbrain/reims-vgpu) to run QEMU with KVM. reims-vgpu maps the guest's Metal calls to your host GPU through Vulkan.
2. **Window tracking.** An SSH session into the guest reports each macOS window's bounds, stacking order and clipboard changes.
3. **Drawing.** In independent mode, a macOS helper streams each window by ID with ScreenCaptureKit. SDL3 draws attached modal dialogs inside their app's window by default. In desktop crop mode, LSM crops every window out of QEMU's VNC framebuffer or a fresh QMP screenshot and presents it through SDL3 as its own Linux window.
4. **Input.** Keyboard and mouse events go to the guest over the QEMU Machine Protocol (QMP). In independent mode, the helper checks which guest window will receive the input and posts it in macOS itself. Input goes through QMP when macOS secure input is on, for Caps Lock, and while an input method such as Korean or Japanese is selected. While LSM is connected, any program running as the VM's macOS user can also send keys and clicks through the helper, even without its own Accessibility permission. This is accepted for the alpha. LSM gives QEMU two QMP sockets of its own, for input and for frames, in `$XDG_RUNTIME_DIR/lsm`. When the VM was started from another session, or by an older LSM that kept them in the VM folder, LSM uses the sockets the running QEMU was started with, so a restart isn't needed.

In independent mode, the compositor controls the Linux window size. The helper uses macOS Accessibility to match the guest window size without mirroring its placement. See [Hyprland setup](hyprland.md).
