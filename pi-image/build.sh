#!/usr/bin/env bash
# SPDX-License-Identifier: MIT
#
# pi-image/build.sh - an SD card image for the Raspberry Pi 4 and 5, with the
# suite built and set to start at boot. See pi-image/README.md.
#
#   sudo pi-image/build.sh [--desktop] [output folder]      (default dist/)
#
#   --desktop   with the Raspberry Pi desktop and a browser; otherwise lite
#
# The image has the last commit of this clone (not uncommitted changes). It is
# made with pi-gen, Raspberry Pi's own image builder, on 64-bit Arm Linux (a Pi
# 5, GitHub's Arm machines) - on a PC everything is emulated: many hours.
#
# Environment:
#   PI_USER / PI_PASSWORD   the Linux login (krakenrf / krakensdr)
#   WIFI_COUNTRY            krakensdr.txt's first value (US)
#   JOBS                    parallel compile jobs (default: all cores)
#   SUITE_CPU               the oldest CPU it must run on (cortex-a72 = Pi 4)
#   WORK_DIR                scratch folder, ~20 GB (desktop ~30) (default pi-image/work)
set -Eeuo pipefail
trap 'echo "build.sh ABORTED at line $LINENO: $BASH_COMMAND" >&2' ERR
die() { echo "Error: $*" >&2; exit 1; }

# pi-gen's arm64 branch (Debian 13 "trixie"); pinned: an image build must not
# change by itself. Newer commits: https://github.com/RPi-Distro/pi-gen
PIGEN_REPO=https://github.com/RPi-Distro/pi-gen
PIGEN_COMMIT=ac7da68984dee90bee0e581a3dd2af067ec824bd
# what the image's clone updates from
SUITE_URL="${SUITE_URL:-https://github.com/krakenrf/krakensdr_suite}"

HERE="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
ROOT="$(dirname "$HERE")"
EDITION=lite
if [[ "${1:-}" == --desktop ]]; then EDITION=desktop; shift; fi
[[ $# -le 1 && "${1:-}" != -* ]] || die "usage: pi-image/build.sh [--desktop] [output folder]"
OUT="${1:-$ROOT/dist}"
WORK="${WORK_DIR:-$HERE/work}"
PI_USER="${PI_USER:-krakenrf}"
PI_PASSWORD="${PI_PASSWORD:-krakensdr}"
WIFI_COUNTRY="${WIFI_COUNTRY:-US}"

[[ "$(id -u)" == 0 ]] || die "run it with sudo (pi-gen mounts disk images)"
[[ "$HERE$WORK" != *[[:space:]]* ]] || die "pi-gen needs a path without spaces"
[[ "$WIFI_COUNTRY" =~ ^[A-Z][A-Z]$ ]] || die "WIFI_COUNTRY must be a two-letter code"

mkdir -p "$WORK" "$OUT"
OUT="$(cd "$OUT" && pwd)"; WORK="$(cd "$WORK" && pwd)"
# a build that was killed can leave the host's /dev mounted in the scratch
# folder: nothing in there is deleted then
unmounted() { ! awk -v d="$WORK/" 'index($2, d) == 1 { f = 1 } END { exit !f }' /proc/mounts; }
unmounted || die "something is still mounted under $WORK (an earlier build was killed) - restart, or umount it"
# root reads a clone that belongs to the user; only for the git calls here
export GIT_CONFIG_GLOBAL="$WORK/gitconfig"
printf '[safe]\n\tdirectory = *\n' > "$GIT_CONFIG_GLOBAL"
g() { git -C "$ROOT" "$@"; }
[[ "$(g rev-parse --is-shallow-repository)" == false ]] || die "a shallow clone: run git fetch --unshallow first"
[[ -z "$(g --no-optional-locks diff --name-only HEAD --)" ]] || echo "Note: uncommitted changes are not in the image"
COMMIT="$(g rev-parse HEAD)"
NAME="KrakenSDR-Pi4-Pi5-${EDITION^}-r$(g rev-list --count HEAD)"

if [[ "$(cat "$WORK/pi-gen/.commit" 2>/dev/null)" != "$PIGEN_COMMIT" ]]; then
    rm -rf "$WORK/pi-gen"
    git init -q "$WORK/pi-gen"
    git -C "$WORK/pi-gen" fetch -q --depth 1 "$PIGEN_REPO" "$PIGEN_COMMIT"
    git -C "$WORK/pi-gen" checkout -q FETCH_HEAD
    echo "$PIGEN_COMMIT" > "$WORK/pi-gen/.commit"
fi
touch "$WORK/pi-gen/stage2/SKIP_IMAGES"        # not Raspberry Pi OS Lite itself too
rm -rf --one-file-system "$WORK/stage-krakensdr" "$WORK/image" "$WORK/deploy"
cp -R "$HERE/stage-krakensdr" "$WORK/"
STAGES="$WORK/pi-gen/stage0 $WORK/pi-gen/stage1 $WORK/pi-gen/stage2"
if [[ "$EDITION" == desktop ]]; then
    STAGES+=" $WORK/pi-gen/stage3"             # the desktop, without stage4's applications
else
    touch "$WORK/stage-krakensdr/00-desktop/SKIP"
fi
g bundle create "$WORK/suite.bundle" HEAD

q() { printf '%s=%q\n' "$1" "$2"; }
{
    q IMG_NAME krakensdr
    q PI_GEN_RELEASE "KrakenSDR ${NAME##*-}"
    q IMG_FILENAME "$NAME"
    q ARCHIVE_FILENAME "$NAME"
    q DEPLOY_COMPRESSION xz
    q WORK_DIR "$WORK/image"
    q DEPLOY_DIR "$WORK/deploy"
    q STAGE_LIST "$STAGES $WORK/stage-krakensdr"
    q TARGET_HOSTNAME krakensdr
    q FIRST_USER_NAME "$PI_USER"
    q FIRST_USER_PASS "$PI_PASSWORD"
    q DISABLE_FIRST_BOOT_USER_RENAME 1         # no setup questions on a headless Pi
    q ENABLE_SSH 0                             # krakensdr.txt: SSH=on
    q ENABLE_CLOUD_INIT 0                      # krakensdr.txt instead
    q WPA_COUNTRY "$WIFI_COUNTRY"
    q LOCALE_DEFAULT en_US.UTF-8
    q KEYBOARD_KEYMAP us
    q KEYBOARD_LAYOUT "English (US)"
    q TIMEZONE_DEFAULT Etc/UTC
    q GIT_HASH "$PIGEN_COMMIT"
    for v in SUITE_BUNDLE="$WORK/suite.bundle" SUITE_COMMIT="$COMMIT" SUITE_URL="$SUITE_URL" \
             SUITE_CPU="${SUITE_CPU:-cortex-a72}" SUITE_JOBS="${JOBS:-$(nproc)}" \
             SUITE_EDITION="$EDITION"; do
        echo "export $(q "${v%%=*}" "${v#*=}")"
    done
} > "$WORK/config"
# (its packages too: krakensdr.txt does what cloud-init would)
touch "$WORK/pi-gen/stage2/04-cloud-init/SKIP"

( unset GIT_CONFIG_GLOBAL; cd "$WORK/pi-gen" && ./build.sh -c "$WORK/config" )

IMG="$WORK/deploy/$NAME.img.xz"
[[ -f "$IMG" ]] || die "pi-gen made no $NAME.img.xz"
(( $(stat -c %s "$IMG") < 2147483648 )) || die "the image is over GitHub's 2 GiB limit for a release file"
mv -f "$IMG" "$OUT/"
( cd "$OUT" && sha256sum "$NAME.img.xz" > "$NAME.img.xz.sha256" )
[[ -z "${SUDO_UID:-}" ]] || chown "$SUDO_UID:${SUDO_GID:-$SUDO_UID}" "$OUT/$NAME".img.xz*
if unmounted; then rm -rf --one-file-system "$WORK/image"; fi
echo "Image: $OUT/$NAME.img.xz ($(du -h "$OUT/$NAME.img.xz" | cut -f1))"
