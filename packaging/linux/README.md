# Linux packaging

`build.sh` builds the LSM client once, in a Debian 12 container, with SDL3 linked in statically.
`package.sh` turns that build into five files with the same binary:

| File | Built with |
| --- | --- |
| `LSM-linux-x86_64.tar.gz` | `tar`, relocatable, with `runtime-deps.sh` |
| `LSM-Installer-<version>-x86_64.run` | `installer.sh` with the archive appended: installs for one user, then opens the LSM app |
| `lsm_<version>_amd64.deb` | [nfpm](https://nfpm.goreleaser.com/) from `nfpm.yaml` |
| `lsm-<version>.x86_64.rpm` | nfpm from `nfpm.yaml` |
| `LSM-<version>-x86_64.AppImage` | `mksquashfs` and the static [type2 runtime](https://github.com/AppImage/type2-runtime) |

All downloads (SDL3, nfpm, the AppImage runtime) are pinned to a version and checked against a
SHA-256. `smoke.sh` checks one set of files in a distro container.

Every release is an **alpha**. The smoke tests do not boot macOS. See `docs/releases.md` for the
branch and release flow, and for what the checks cover.

Build locally in a Debian 12 container (needs root inside it):

```sh
GITHUB_SHA=$(git rev-parse HEAD) LSM_VERSION=0.1.0-alpha.0 bash packaging/linux/build.sh /tmp/lsm-dist
bash packaging/linux/smoke.sh /tmp/lsm-dist
```
