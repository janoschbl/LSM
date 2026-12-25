# Releases

```{warning}
Every release so far is an **alpha**. Releases are tagged `vX.Y.Z-alpha.N` and published as GitHub
prereleases. Only Omarchy has been tested with real hardware.
```

## Branches

| Branch | What goes there |
| --- | --- |
| `dev` | Work in progress. Open pull requests against `dev`. |
| `main` | What gets released. Merge `dev` into `main` when it is ready. Every push to `main` publishes a release. |

## What happens on each event

| Event | GitHub Actions (`release.yml`) |
| --- | --- |
| Pull request to `dev` or `main` | Build all packages, smoke test them in 7 distros |
| Push to `dev` | Nothing |
| Push to `main` | Build, smoke test, tag `vX.Y.Z-alpha.N`, publish the prerelease and attest the files |

`X.Y.Z` comes from `project(LSM VERSION ...)` in `CMakeLists.txt`. `N` counts up from the highest
existing `vX.Y.Z-alpha.*` tag. To start a new version, change the version in `CMakeLists.txt`.

## What the checks cover

Each smoke job runs `packaging/linux/smoke.sh` in a clean container:

- Every file matches `SHA256SUMS`, and every file is listed in it.
- The `.tar.gz` unpacks into a path with spaces, its `runtime-deps.sh` installs the client
  libraries, and `ldd` finds every library.
- The AppImage extracts and runs.
- The `.run` installer installs into a scratch home, `lsm prepare` finds its script and stops on an old kernel, and `--uninstall` removes it.
- The `.deb` (Ubuntu, Debian) or `.rpm` (Fedora) installs with the package manager and passes
  `dpkg --verify` or `rpm -V`. Removing it leaves no files behind.
- For each form, `lsm --version` matches the release, `lsm doctor` finds its guest scripts and a
  stand-in `reims-ctl`, and `lsm desktop` writes a launcher and refuses a bundle id that is a path.

The checks do not start a VM, use KVM, or touch a GPU, so a passing release can still fail to boot
macOS. That is why every release is marked alpha.
