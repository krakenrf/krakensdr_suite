#!/usr/bin/env bash
# tests/crossbuild/macos.sh WORK_DIR [JOBS] - the macOS (arm64) build on Linux.
#
# Runs the project's own install.sh, unchanged, on a clean copy of this
# checkout, as GitHub's macOS job does. WORK_DIR/tree gets the Mach-O
# programs. First in PATH are stand-ins for a Mac's commands (macos/tools):
# uname, sw_vers, brew (Homebrew's own arm64 libraries), and clang = zig's,
# with its macOS headers. No Apple SDK: the few framework calls the suite
# makes are declared in macos/sdk. Nothing built here can be run here.
#
#   macos.sh WORK_DIR JOBS CMD...   runs CMD in an existing WORK_DIR/tree
set -euo pipefail
HERE=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)
ROOT=$(cd "${CROSSBUILD_ROOT:-$HERE/../..}" && pwd)
. "$HERE/env.sh"
[ $# -ge 1 ] || die "usage: macos.sh WORK_DIR [JOBS [CMD...]]"
mkdir -p "$1"
WORK=$(cd "$1" && pwd) JOBS=${2:-$(nproc)}
shift; [ $# = 0 ] || shift
[ -x "$TC/zig/zig" ] && [ -d "$TC/brew/opt" ] && [ -d "$TC/src/librtlsdr" ] ||
    die "the cross-build tools are not installed: tests/crossbuild/setup.sh"

export KM_HERE=$HERE/macos KM_BIN=$WORK/bin KM_SDK=$HERE/macos/sdk KM_SDKLIB=$WORK/sdklib
export KM_PREFIX=$WORK/homebrew KM_BREW=$TC/brew KM_MACOS=${KM_MACOS:-12.0}
export KM_COMMANDS=$WORK/commands
export ZIG_GLOBAL_CACHE_DIR=$TC/work/macos-zig ZIG_LOCAL_CACHE_DIR=$WORK/zig-cache
export CCACHE_DIR=$TC/ccache-macos CCACHE_MAXSIZE=2G CCACHE_BASEDIR=$WORK CCACHE_COMPILERTYPE=clang CCACHE_NOHASHDIR=1
# zig's wrappers below are made anew each time: its version stands for them
CCACHE_COMPILERCHECK="string:$("$TC/zig/zig" version)"
export CCACHE_COMPILERCHECK
unset CCACHE_DISABLE MACOSX_DEPLOYMENT_TARGET CFLAGS CXXFLAGS LDFLAGS CC CXX MAKEFLAGS
export PKG_CONFIG_LIBDIR=$KM_PREFIX/lib/pkgconfig:$KM_PREFIX/share/pkgconfig
unset PKG_CONFIG_PATH
# the copy is not a checkout of its own: git would find the one above it
export GIT_CEILING_DIRECTORIES=$WORK/tree:$WORK
export PATH=$KM_BIN:/usr/local/sbin:/usr/local/bin:/usr/sbin:/usr/bin:/sbin:/bin
export JOBS

if [ $# -gt 0 ]; then cd "$WORK/tree"; exec "$@"; fi

rm -rf "$KM_BIN" "$KM_SDKLIB" "$KM_PREFIX" "$KM_COMMANDS" "$ZIG_LOCAL_CACHE_DIR"
mkdir -p "$KM_BIN" "$KM_SDKLIB" "$KM_PREFIX" "$KM_COMMANDS" "$ZIG_GLOBAL_CACHE_DIR" "$CCACHE_DIR"
for t in brew cmake uname sw_vers; do ln -s "$KM_HERE/tools/$t" "$KM_BIN/$t"; done
for t in cc c++ gcc g++ clang clang++; do ln -s "$KM_HERE/tools/clang" "$KM_BIN/$t"; done
for t in nproc timeout setsid ldconfig sudo apt-get udevadm free flock; do ln -s "$KM_HERE/tools/missing" "$KM_BIN/$t"; done
for t in cc c++; do printf '#!/bin/sh\nexec "%s" %s "$@"\n' "$TC/zig/zig" $t > "$KM_BIN/zig-$t"; done
for t in ar ranlib; do printf '#!/bin/sh\nexec "%s" %s "$@"\n' "$TC/zig/zig" $t > "$KM_BIN/$t"; done
printf '#!/bin/sh\nexit 0\n' > "$KM_BIN/xcode-select"
printf '#!/bin/sh\ncase "$*" in *memsize*) echo 17179869184 ;; *ncpu*) echo %s ;; esac\n' "$JOBS" > "$KM_BIN/sysctl"
chmod +x "$KM_BIN"/*
# in Apple's SDK, not Homebrew's to install
for f in sqlite/lib/libsqlite3.dylib zlib/lib/libz.dylib; do ln -s "$KM_BREW/opt/$f" "$KM_SDKLIB/"; done
mkdir "$KM_SDKLIB/include"
ln -s "$KM_BREW"/opt/sqlite/include/*.h "$KM_SDKLIB/include/"

copy_tree "$WORK/tree"
rm -rf "$WORK/tree/librtlsdr/.git" "$WORK/tree/librtlsdr/build"     # no .git: install.sh builds it as it is
cd "$WORK/tree"
exec ./install.sh
