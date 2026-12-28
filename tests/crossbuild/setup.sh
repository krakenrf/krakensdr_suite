#!/usr/bin/env bash
# tests/crossbuild/setup.sh - what the Windows, macOS and other Linux test builds need, on a
# Linux x86_64 PC, without root: about 8 GB in ~/.cache/kraken_toolchains
# (KRAKEN_TOOLCHAINS names another folder). Run it again to update; delete the
# folder to undo it. Nothing outside that folder is changed.
#
#   arch/     a small Arch Linux in a folder (entered with bubblewrap): its
#             mingw-w64 GCC is the same release as MSYS2's, and Wine runs the result
#   ucrt64/   MSYS2's own UCRT64 libraries, the packages windows/build.sh installs
#   debian/   Debian stable: its arm64 cross compiler, the arm64 libraries that
#             install.sh installs on a Raspberry Pi, and qemu to run the result
#   zig/      clang + the macOS libc headers, for the macOS build
#   brew/     Homebrew's arm64 libraries, the packages install.sh installs
#   src/      the sources both builds fetch (librtlsdr fork, uWebSockets, liquid-dsp)
#
# Every archive is checked against its publisher's checksum.
set -euo pipefail
HERE=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)
ROOT=$(cd "$HERE/../.." && pwd)
. "$HERE/env.sh"
[ "$(uname -sm)" = "Linux x86_64" ] || die "needs Linux on x86_64"
for t in bwrap curl zstd tar python3 git; do command -v $t >/dev/null || die "needs $t (apt install bubblewrap curl zstd tar python3 git)"; done
bwrap --ro-bind / / --unshare-user --uid 0 --gid 0 true 2>/dev/null || die "bubblewrap can't make a user namespace here"
mkdir -p "$TC/dl"
MIRROR=${ARCH_MIRROR:-https://fastly.mirror.pkgbuild.com}

if [ ! -x "$TC/arch/usr/bin/pacman" ]; then
    say "Arch Linux base"
    curl -fsSL --retry 3 -o "$TC/dl/sha256sums.txt" https://geo.mirror.pkgbuild.com/iso/latest/sha256sums.txt
    want=$(awk '$2 == "archlinux-bootstrap-x86_64.tar.zst" { print $1 }' "$TC/dl/sha256sums.txt")
    curl -fL --retry 3 -# -o "$TC/dl/bootstrap.tar.zst" "$MIRROR/iso/latest/archlinux-bootstrap-x86_64.tar.zst"
    echo "$want  $TC/dl/bootstrap.tar.zst" | sha256sum -c --quiet - || die "the Arch archive is damaged"
    mkdir -p "$TC/arch"
    # (file capabilities can't be set without root: tar complains and goes on)
    zstd -dc "$TC/dl/bootstrap.tar.zst" | bwrap --ro-bind / / --dev /dev --proc /proc --bind "$TC/arch" "$TC/arch" \
        --unshare-user --uid 0 --gid 0 tar x -C "$TC/arch" --strip-components=1 --no-same-owner --exclude='dev/*' 2>/dev/null || true
    rm -f "$TC/dl/bootstrap.tar.zst"
    [ -x "$TC/arch/usr/bin/pacman" ] || die "could not unpack the Arch archive"
    chmod u+w "$TC/arch"   # (read-only in the archive; the builds add their mount points)
    in_arch bash -c 'sed -i -e "s/^DownloadUser/#DownloadUser/" -e "s/^CheckSpace/#CheckSpace/" \
        -e "/^\[options\]/a DisableSandbox\nDisableDownloadTimeout\nParallelDownloads = 6" /etc/pacman.conf
        pacman-key --init && pacman-key --populate archlinux' >/dev/null 2>&1
fi
say "Compilers and Wine (pacman)"
in_arch bash -c "
printf 'Server = %s/\$repo/os/\$arch\nServer = https://geo.mirror.pkgbuild.com/\$repo/os/\$arch\n' '$MIRROR' > /etc/pacman.d/mirrorlist
rm -f /var/lib/pacman/db.lck
for i in 1 2 3; do pacman -Syu --noconfirm --needed base-devel git cmake ninja libusb eigen openssl opus libjpeg-turbo zlib sqlite mingw-w64-gcc wine python python-numpy ccache rsync nodejs && break; done
yes | pacman -Scc >/dev/null 2>&1; x86_64-w64-mingw32-g++ --version | head -1" | tail -1

say "MSYS2 UCRT64 libraries"
python3 -I "$HERE/fetch_packages.py" msys2 "$TC/ucrt64" "$ROOT/windows/build.sh"
say "Debian arm64 libraries and cross compiler"
python3 -I "$HERE/fetch_packages.py" debian "$TC/debian" "$ROOT/install.sh"
say "zig"
python3 -I "$HERE/fetch_packages.py" zig "$TC/zig"
say "Homebrew libraries (arm64)"
python3 -I "$HERE/fetch_packages.py" brew "$TC/brew"
say "libc++ 14 (an older Mac's C++ library)"
python3 -I "$HERE/fetch_packages.py" libcxx14 "$TC/work/macos-libcxx14"

say "Sources"
clone() {   # DIR URL COMMIT-or-empty
    if [ ! -d "$TC/src/$1/.git" ]; then git clone -q "$2" "$TC/src/$1"; else git -C "$TC/src/$1" fetch -q origin; fi
    git -C "$TC/src/$1" checkout -q --force "${3:-origin/HEAD}"
}
mkdir -p "$TC/src"
clone librtlsdr https://github.com/krakenrf/librtlsdr ""
clone uWebSockets https://github.com/uNetworking/uWebSockets "$(sed -n 's/^UWS_COMMIT ?= *//p' "$ROOT/kraken_doa_v2/Makefile")"
git -C "$TC/src/uWebSockets" submodule update -q --init uSockets
clone liquid-dsp "$(sed -n 's/^LIQUID_REPO[ ?:]*= *//p' "$ROOT/kraken_doa_v2/liquid.mk")" \
    "$(sed -n 's/^LIQUID_COMMIT[ ?:]*= *//p' "$ROOT/kraken_doa_v2/liquid.mk")"
clone libdatachannel "$(sed -n 's/^RTC_REPO[ ?:]*= *//p' "$ROOT/kraken_doa_v2/rtc.mk")" \
    "$(sed -n 's/^RTC_COMMIT[ ?:]*= *//p' "$ROOT/kraken_doa_v2/rtc.mk")"
git -C "$TC/src/libdatachannel" submodule update -q --init deps/plog deps/usrsctp deps/libjuice
date +%F > "$TC/ready"
say "Ready: $(du -sh "$TC" | cut -f1) in $TC"
