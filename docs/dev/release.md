# Releases: the SD card image and the Windows package

Added 2026-12-23 at the user's request: ready-to-use Raspberry Pi 4 / 5
images (Lite and with a desktop) and a Windows download, built on demand, instead of by hand.

`.github/workflows/release.yml` runs only when asked:

- **Actions -> Release -> Run workflow**: `draft` (default: a release only
  maintainers see - boot the image, then press Publish), `release` (public at
  once) or `files only` (download from the run's page). Each product can be
  left out.
- **a pushed tag** `v<N>...` / `r<N>...`: a draft for that tag.

Without a tag the release is named `r<commits>`, the web pages' version
(`version.md`). Building a draft again replaces its files; a published release
is never changed. For a release on every push to main, add `branches: [main]`
under `push:` (each one is a full image build).

| Job | Machine | Makes |
|---|---|---|
| `windows` | windows-latest, as `build.yml` | `windows/build.sh` + `package.sh` -> `KrakenSDR-Windows-r<N>.zip` |
| `pi-image` (lite, desktop) | ubuntu-24.04-arm | `pi-image/build.sh [--desktop]` -> `KrakenSDR-Pi4-Pi5-Lite-r<N>.img.xz`, `...-Desktop-r<N>.img.xz` |
| `publish` | the only one with write access | checks the SHA-256 files, `gh release create` |

GitHub's limit is 2 GiB per release file; `build.sh` fails above it.

## The image (`pi-image/`)

pi-gen (Raspberry Pi's own builder, pinned `PIGEN_COMMIT`) makes Raspberry Pi
OS; `stage-krakensdr/` adds the suite. It handles growing the filesystem,
new SSH host keys and the machine id at the first start.

- **CPU**: everything else in the suite is built `native`, which on GitHub's
  Arm servers gives a program that dies on a Pi ("Illegal instruction"). The
  image's clone has `.kraken_cpu` = `cortex-a72` (untracked): the Makefiles,
  `liquid.mk` and `autobuild.sh` build for that CPU instead of `native`, now and
  at every later update on the Pi. A file and not a make variable, so run.sh's
  automatic build at the first start agrees that everything is built. For a Pi
  5's own instructions: delete `.kraken_cpu` and restart (a full build).
- **The suite** (`files/build-suite`) is a normal clone with the public
  repository as `origin`, so Setup Settings -> Update works. An image of commits
  that aren't on origin/main can't update until they are.
- **Nothing of one receiver may be in it**: install.sh makes the HTTPS
  certificate authority; `build-suite` deletes it (run.sh makes one per Pi) and
  `01-run.sh` fails the build if a key, certificate, token or settings file is
  left.
- **`krakensdr.txt`** on the FAT partition is applied at every start by
  `krakensdr-config` (WiFi profiles into `/run`, country, SSH, password), read
  as text and never executed. A bad hotspot name or password falls back to the
  defaults, so a typo can't lock anyone out. The page's WiFi country setting changes
  `WIFI_COUNTRY` there (`kraken_doa_v2/docs/dev/wifi-country.md`).
- **`krakensdr-wifi`** decides between a known network and the hotspot;
  `krakensdr-start` waits for it (the certificate then names the right
  address) and passes `HARDWARE` to run.sh.
- cloud-init is left out (`krakensdr.txt` does its job). netplan is not:
  Raspberry Pi's NetworkManager depends on it. It only manages profiles named
  `netplan-*`, so ours in `/run` stay as written.
- **Editions**: Lite, and `--desktop` = pi-gen's stage3 (without stage4's
  applications) + `00-desktop/` (Chromium, on-screen keyboard, VNC, a KrakenSDR
  icon). Everything else is the same. Estimate 2026-12-23 from the package
  lists: 0.56 GB of packages for Lite, 1.2 GB with the desktop.
- **SSH and VNC are off** (SSH: the user's decision, 2026-12-23) until `krakensdr.txt` says `on`: the login is the same
  on every card and public. wayvnc enables itself when installed, so the stage
  disables it, and `01-run.sh` fails the build if either is on.

## Voice codecs

Never in either package (`licensing.md`): `package.sh` copies named files only,
and the image is built from a fresh clone.
